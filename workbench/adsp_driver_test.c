/*
 * The audio DSP's bring-up and its link (drivers/board/adsp.c), compiled as it is into a host program, its parts
 * that need no TrustZone and no running DSP called one at a time: against a model of the doorbells (IPCC) and of
 * the shared memory with GLINK's queues and the DSP's items in it, the DSP's side of them played by the test. What
 * is tested: an answer the DSP gives to a request for an intent on one channel is not taken for the answer on
 * another that has its number on our side; an intent of the DSP's told again is known once, at its new size;
 * once the DSP says it has given up, nothing sent to it waits for an intent or an answer of its; what the DSP
 * writes reaches the log only as printable text; and the DSP's QRTR hello on a channel it has closed and opened
 * again is answered, as the first one was.
 *
 *   adsp_driver_test SCENARIO      one scenario a process: the driver keeps its state in statics
 */
#include <sys/mman.h>
#include <unistd.h>

#include "fakekernel.h"

extern char log_text[];

/* ---- the made-up SoC's blocks (workbench/devices/phone-video: ipc { }) ---------------------------------------- */

#define IPCC_AT         0x00408000u
#define AOSS_AT         0x0c300000u
#define SMEM_BYTES      0x200000u

/* IPCC: the doorbells recorded, the one at the front named until it is cleared */
static uint32_t pending[16];
static unsigned pending_count;
static uint32_t aoss_regs[0x400 / 4];

static uint8_t *smem_bytes;                     /* the shared memory: the driver reads it as memory and through rd() */

static bool
in_smem(vm_offset_t address)
{
	return smem_bytes != NULL && address >= (vm_offset_t)smem_bytes && address < (vm_offset_t)smem_bytes + SMEM_BYTES;
}

uint32_t
hakios_test_rd(vm_offset_t address)
{
	uint32_t value;

	if (in_smem(address)) {
		memcpy(&value, (const void *)address, 4);
		return value;
	}
	if (address == IPCC_AT + 0x10) {                                /* (IPCC_RECEIVED) */
		return pending_count ? pending[0] : 0xffffffffu;
	}
	if (address >= AOSS_AT && address < AOSS_AT + 0x400) {
		return aoss_regs[(address - AOSS_AT) / 4];
	}
	return 0;
}

void
hakios_test_wr(vm_offset_t address, uint32_t value)
{
	if (in_smem(address)) {
		memcpy((void *)address, &value, 4);
		return;
	}
	if (address == IPCC_AT + 0x1c) {                                /* (IPCC_CLEAR): that one heard, the next named */
		for (unsigned i = 0; i < pending_count; i++) {
			if (pending[i] == value) {
				memmove(&pending[i], &pending[i + 1], (pending_count - i - 1) * sizeof(pending[0]));
				pending_count--;
				break;
			}
		}
	}
}

vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return phys; }
vm_offset_t ml_io_map_wcomb(vm_offset_t phys, vm_size_t size __unused) { return phys; }
void ml_io_unmap(vm_offset_t address __unused, vm_size_t size __unused) { }

vm_offset_t
ml_io_map_unmappable(vm_offset_t phys __unused, vm_size_t size, unsigned int flags __unused)
{
	return size == SMEM_BYTES ? (vm_offset_t)smem_bytes : 0;
}

uint64_t kvtophys(vm_offset_t va) { return va; }

/* (what adsp.c calls elsewhere: these scenarios reach none of it, or nothing of it that answers) */
struct fake_lock hakios_aop_mailbox_lock = { PTHREAD_MUTEX_INITIALIZER }, hakios_smem_alloc_lock = { PTHREAD_MUTEX_INITIALIZER };
void hakios_rpmh_lock(void) { }
void hakios_rpmh_unlock(void) { }
const uint8_t *hakios_image_file(const char *dir __unused, const char *name __unused, uint64_t *size __unused, int *disk __unused)
{
	return NULL;
}
struct hakios_battery_state;
void hakios_battery_report(const struct hakios_battery_state *state __unused) { }
void hakios_sound_dsp_up(void) { }
void hakios_sound_dsp_down(void) { }
void hakios_voice_dsp_up(void) { }
void hakios_voice_dsp_down(void) { }
void hakios_sound_quiesce(void) { }
void hakios_mic_dsp_up(void) { }
void hakios_mic_dsp_down(void) { }
/* the sensor hub's two drivers (board/ssc.c, board/fastrpc.c), with sensors=1: not under test here */
struct hakios_qrtr_ops;
void hakios_ssc_dsp_up(const struct hakios_qrtr_ops *transport __unused) { }
void hakios_ssc_dsp_down(void) { }
void hakios_fastrpc_dsp_up(void) { }
void hakios_fastrpc_dsp_down(void) { }
void hakios_fastrpc_input(const uint8_t *data __unused, uint32_t length __unused) { }
void loader_return(void) { }

#pragma GCC diagnostic ignored "-Wformat"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#define __offsetof offsetof
#define os_atomic_load(pointer, order)          __atomic_load_n((pointer), __ATOMIC_SEQ_CST)
#define VM_WIMG_IO 2
#define KERNEL 1
#define HAKIOS_MMIO_TEST 1
#include "board/board.c"
#define get adsp_get
#include "board/adsp.c"

/* mpss.c is not part of this test: no modem is brought up first */
bool
hakios_mpss_early_pending(void)
{
	return false;
}

/* Mock peer MPSS QRTR bridge endpoints for adsp_driver_test */
static struct {
	struct hakios_qrtr_bridge_pkt hdr;
	uint8_t data[256];
} mock_mpss_rx[32];
static unsigned mock_mpss_rx_count;
static unsigned mock_mpss_replay_calls;
static unsigned mock_mpss_lookup_calls;
static bool mock_mpss_has_servreg66;

static void
mock_mpss_bridge_reset(void)
{
	memset(mock_mpss_rx, 0, sizeof(mock_mpss_rx));
	mock_mpss_rx_count = 0;
	mock_mpss_replay_calls = 0;
	mock_mpss_lookup_calls = 0;
	mock_mpss_has_servreg66 = false;
}

int
hakios_mpss_qrtr_forward(const struct hakios_qrtr_bridge_pkt *hdr, const void *data)
{
	if (hdr == NULL || mock_mpss_rx_count >= 32u) {
		return EAGAIN;
	}
	mock_mpss_rx[mock_mpss_rx_count].hdr = *hdr;
	if (data != NULL && hdr->size > 0u) {
		uint32_t n = hdr->size < sizeof(mock_mpss_rx[0].data) ? hdr->size : (uint32_t)sizeof(mock_mpss_rx[0].data);
		memcpy(mock_mpss_rx[mock_mpss_rx_count].data, data, n);
	}
	mock_mpss_rx_count++;
	return 0;
}

unsigned
hakios_mpss_qrtr_replay_servers(uint32_t to_node)
{
	mock_mpss_replay_calls++;
	if (!mock_mpss_has_servreg66) {
		return 0;
	}
	struct qrtr_control ctrl = {
		.command = QRTR_NEW_SERVER,
		.words = { 66u, (180u << 8) | 1u, HAKIOS_QRTR_NODE_MPSS, 1u },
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
	return hakios_adsp_qrtr_forward(&bpkt, &ctrl) == 0 ? 1u : 0u;
}

unsigned
hakios_mpss_qrtr_lookup_servers(uint32_t to_node, uint32_t service, uint32_t instance)
{
	mock_mpss_lookup_calls++;
	if (!mock_mpss_has_servreg66) {
		return 0;
	}
	if (service != 0u && service != 66u) {
		return 0;
	}
	if (instance != 0u && instance != ((180u << 8) | 1u)) {
		return 0;
	}
	struct qrtr_control ctrl = {
		.command = QRTR_NEW_SERVER,
		.words = { 66u, (180u << 8) | 1u, HAKIOS_QRTR_NODE_MPSS, 1u },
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
	return hakios_adsp_qrtr_forward(&bpkt, &ctrl) == 0 ? 1u : 0u;
}

void
hakios_mpss_qrtr_bridge_stats(const char *tag __unused)
{
}
#undef get
#undef printf

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)
#define WAIT_FOR(cond, ms) do { for (int waited = 0; !(cond) && waited < (ms); waited += 5) usleep(5000); } while (0)

/* the phone, with the driver's blocks where hakios_adsp_init() and the first steps put them, and no pauses */
static void
phone(void)
{
	board = "phone-video";
	boot_args = "";
	fake_delay_divisor = 5;
	aoss.phys = hakios_board()->ipc.aoss;
	ipcc.phys = hakios_board()->ipc.ipcc;
	need(&aoss);                            /* (as steps 3 and 7 leave them) */
	need(&ipcc);
	pause_ms = 0;
	new_from = ~0u;
	step = 9;
}

/* ---- the shared memory, laid out as a boot loader does (workbench/smem_test.c) ---------------------------- */

#define TABLE           (SMEM_BYTES - 0x1000u)
#define OURS_WITH_ADSP  0x10000u                /* the partition of processors 0 and 2 */
static unsigned partitions;

static void
smem_partition_at(uint32_t offset, uint32_t size, uint16_t one, uint16_t other)
{
	struct smem_table_entry entry = { .offset = offset, .size = size, .host0 = one, .host1 = other, .cacheline = 64 };
	struct smem_partition header = { .magic = "$PRT", .host0 = one, .host1 = other, .size = size,
		                         .free_uncached = sizeof(header), .free_cached = size };
	struct smem_table table;

	memcpy(smem_bytes + TABLE + sizeof(table) + partitions * sizeof(entry), &entry, sizeof(entry));
	memcpy(&table, smem_bytes + TABLE, sizeof(table));
	table.count = ++partitions;
	memcpy(smem_bytes + TABLE, &table, sizeof(table));
	memcpy(smem_bytes + offset, &header, sizeof(header));
}

/* an item of the partition of us and the DSP, `length` bytes, from the bottom; where its bytes are */
static uint32_t
smem_item_made(uint16_t item, const void *data, uint32_t length)
{
	struct smem_partition header;
	uint32_t padded = (length + 7) & ~7u;
	struct smem_entry entry = { .canary = SMEM_CANARY, .item = item, .size = padded, .padding_data = (uint16_t)(padded - length) };
	uint32_t where;

	memcpy(&header, smem_bytes + OURS_WITH_ADSP, sizeof(header));
	where = OURS_WITH_ADSP + header.free_uncached + sizeof(entry);
	memcpy(smem_bytes + OURS_WITH_ADSP + header.free_uncached, &entry, sizeof(entry));
	if (data != NULL) {
		memcpy(smem_bytes + where, data, length);
	}
	header.free_uncached += sizeof(entry) + padded;
	memcpy(smem_bytes + OURS_WITH_ADSP, &header, sizeof(header));
	return where;
}

static void
shared_memory(void)
{
	struct smem_table table = { .magic = "$TOC", .version = 1 };

	smem_bytes = aligned_alloc(4096, SMEM_BYTES);
	memset(smem_bytes, 0, SMEM_BYTES);
	memcpy(smem_bytes + TABLE, &table, sizeof(table));
	smem_partition_at(OURS_WITH_ADSP, 0x40000, SMEM_US, SMEM_ADSP);
}

/* GLINK's descriptor and two queues of 4K, found by the driver as step 8 finds them */
#define QUEUE_BYTES     0x1000u
static uint32_t descriptor_at, ours_at, theirs_at, ours_read;

static uint32_t
smem_u32(uint32_t offset)
{
	uint32_t value;

	memcpy(&value, smem_bytes + offset, 4);
	return value;
}

static void
smem_set_u32(uint32_t offset, uint32_t value)
{
	memcpy(smem_bytes + offset, &value, 4);
}

static void
glink_queues(void)
{
	descriptor_at = smem_item_made(ITEM_GLINK_DESCRIPTOR, NULL, 32);
	ours_at = smem_item_made(ITEM_GLINK_OUR_QUEUE, NULL, QUEUE_BYTES);
	theirs_at = smem_item_made(ITEM_GLINK_THEIR_QUEUE, NULL, QUEUE_BYTES);
	CHECK(glink_find(), "the driver finds GLINK's items");
	ours_read = 0;
}

/* a message of the DSP's into its queue, padded to eight, and its head moved (under the link's lock: a sender pumps) */
static void
dsp_says(uint16_t command, uint16_t param1, uint32_t param2, const void *more, uint32_t more_length)
{
	struct glink_message message = { command, param1, param2 };
	uint32_t head;

	lck_mtx_lock(&glink_lock);
	head = smem_u32(descriptor_at + GLINK_THEIR_HEAD);
	head += glink_queue_put(smem_bytes + theirs_at, QUEUE_BYTES, head, &message, sizeof(message), more, more_length);
	smem_set_u32(descriptor_at + GLINK_THEIR_HEAD, head % QUEUE_BYTES);
	lck_mtx_unlock(&glink_lock);
}

static void
dsp_opens(uint16_t channel, const char *name, uint32_t name_length)
{
	char padded[64] = { 0 };

	memcpy(padded, name, name_length);
	dsp_says(GLINK_OPEN, channel, name_length, padded, (name_length + 7) & ~7u);
}

/* a whole packet of the DSP's on its channel into our intent */
static void
dsp_sends(uint16_t channel, uint32_t intent, const void *data, uint32_t length)
{
	uint8_t more[512] = { 0 };
	uint32_t words[2] = { length, 0 };

	memcpy(more, words, sizeof(words));
	memcpy(more + 8, data, length);
	dsp_says(GLINK_DATA, channel, intent, more, 8 + length);
}

/* what the driver makes of it all */
static void
pump(void)
{
	lck_mtx_lock(&glink_lock);
	glink_pump();
	lck_mtx_unlock(&glink_lock);
}

/* our messages the DSP has not read yet, read now: how many of each command, and the last of each */
static struct glink_message last_of[16];

static void
dsp_reads(unsigned counts[16])
{
	uint32_t head;

	memset(counts, 0, 16 * sizeof(counts[0]));
	lck_mtx_lock(&glink_lock);
	head = smem_u32(descriptor_at + GLINK_OUR_HEAD);
	while (ours_read != head) {
		struct glink_message message;
		uint32_t words[2] = { 0, 0 };

		glink_queue_peek(smem_bytes + ours_at, QUEUE_BYTES, ours_read, 0, &message, sizeof(message));
		if (message.command == GLINK_DATA) {
			glink_queue_peek(smem_bytes + ours_at, QUEUE_BYTES, ours_read, 8, words, sizeof(words));
		}
		counts[message.command & 15]++;
		last_of[message.command & 15] = message;
		ours_read = glink_queue_after(ours_read, (uint32_t)glink_message_length(&message, words[0]), QUEUE_BYTES);
	}
	smem_set_u32(descriptor_at + GLINK_OUR_TAIL, ours_read);
	lck_mtx_unlock(&glink_lock);
}

/* the link as step 9 takes it up, without its thread */
static void
link_taken_up(void)
{
	glink.features = GLINK_INTENT_REUSE;
	glink.up = true;
}

/* a channel of ours opened both ways: the DSP's open (as its number `theirs') and its acknowledgement of ours */
static void
channel_opened(unsigned c, uint16_t theirs)
{
	unsigned counts[16];

	dsp_opens(theirs, glink.channel[c].name, (uint32_t)strlen(glink.channel[c].name) + 1);
	pump();
	dsp_says(GLINK_OPEN_ACK, (uint16_t)glink.channel[c].ours, 0, NULL, 0);
	pump();
	dsp_reads(counts);
	CHECK(glink.channel[c].open, "\"%s\" is open", glink.channel[c].name);
}

/* nothing in the log a terminal would take for anything but text */
static bool
log_printable(void)
{
	for (const char *c = log_text; *c != 0; c++) {
		if (*c != '\n' && (*c < 0x20 || *c > 0x7e)) {
			return false;
		}
	}
	return true;
}

/* ---- scenarios -------------------------------------------------------------------------------------- */

/* a message sent on a channel on a thread of its own, as the sound's and the battery's threads send */
static struct {
	struct glink_channel *channel;
	uint32_t length;
	int error;
	volatile bool done;
	uint64_t took_ms;
} sending;

static void *
send_thread(void *parameter __unused)
{
	static uint8_t data[0x800];
	uint64_t began = mach_absolute_time();

	sending.error = glink_send(sending.channel, data, sending.length);
	sending.took_ms = (mach_absolute_time() - began) / 1000000;
	__atomic_store_n(&sending.done, true, __ATOMIC_RELEASE);
	return NULL;
}

static pthread_t
send_begun(unsigned c, uint32_t length)
{
	pthread_t thread;

	sending.channel = &glink.channel[c];
	sending.length = length;
	sending.done = false;
	pthread_create(&thread, NULL, send_thread, NULL);
	return thread;
}

/*
 * Each side names a channel by its own number, and the DSP answers our request for an intent with its own (Linux's
 * qcom_glink_handle_intent_req_ack() looks the number up among the remote's): the DSP's "PMIC_RTR_ADSP_APPS" is its
 * channel 1, our "IPCRTR" ours 1. Its refusal of an intent on its channel 1 is not the answer to the request
 * "IPCRTR" waits on: that send goes on waiting, and goes out once the DSP grants it its intent.
 */
static void
intent_answer_own_channel(void)
{
	unsigned counts[16] = { 0 };
	uint32_t intent[2] = { 0x800, 9 };
	pthread_t thread;

	phone();
	shared_memory();
	glink_queues();
	link_taken_up();
	channel_opened(CHANNEL_PMIC, 1);
	channel_opened(CHANNEL_QRTR, 7);
	CHECK(glink.channel[CHANNEL_QRTR].ours == 1 && glink.channel[CHANNEL_PMIC].theirs == 1, "the numbers as said");

	thread = send_begun(CHANNEL_QRTR, 0x100);
	for (unsigned waited = 0; counts[GLINK_INTENT_REQUEST] == 0 && waited < 2000; waited += 5) {
		usleep(5000);
		dsp_reads(counts);
	}
	CHECK(counts[GLINK_INTENT_REQUEST] == 1 && last_of[GLINK_INTENT_REQUEST].param1 == 1, "IPCRTR asks for an intent");
	dsp_says(GLINK_INTENT_REQUEST_ACK, 1, 0, NULL, 0);                     /* (the DSP's channel 1: the PMIC's) */
	usleep(100000);
	CHECK(!__atomic_load_n(&sending.done, __ATOMIC_ACQUIRE), "the send on IPCRTR goes on waiting: it returned %d",
	    sending.error);
	dsp_says(GLINK_INTENT_REQUEST_ACK, 7, 1, NULL, 0);                     /* (its channel 7: IPCRTR) */
	dsp_says(GLINK_INTENT, 7, 1, intent, sizeof(intent));
	pthread_join(thread, NULL);
	CHECK(sending.error == 0, "and goes out into the intent granted: %d", sending.error);
	dsp_reads(counts);
	CHECK(counts[GLINK_DATA] == 1 && last_of[GLINK_DATA].param2 == 9, "%u data, into intent %u", counts[GLINK_DATA],
	    last_of[GLINK_DATA].param2);
}

/*
 * The DSP says it has given up while the link runs: a message to it then fails at once, instead of waiting five
 * seconds for an intent a dead DSP never gives, and a question over APR is not waited on for an answer that never
 * comes; the link is taken down, its thread ending.
 */
static void
dsp_gives_up(void)
{
	struct smp2p item = { .magic = SMP2P_MAGIC, .version = 1, .local = SMEM_ADSP, .remote = SMEM_US, .total = 16, .valid = 1 };
	uint32_t intent[2] = { 0x200, 3 }, item_at;
	uint64_t began;
	thread_t thread;
	pthread_t sender;
	bool answered;

	phone();
	shared_memory();
	memcpy(item.entry[0].name, "slave-kernel", 12);
	item.entry[0].value = DSP_READY;
	item_at = smem_item_made(ITEM_SMP2P_THEIRS, &item, sizeof(item));
	glink_queues();
	link_taken_up();
	channel_opened(CHANNEL_APR, 4);
	channel_opened(CHANNEL_QRTR, 5);
	dsp_says(GLINK_INTENT, 4, 1, intent, sizeof(intent));                  /* (one intent for APR, none for IPCRTR) */
	pump();
	link_wanted = link_runs = true;
	CHECK(kernel_thread_start(link_thread, NULL, &thread) == KERN_SUCCESS, "the link's thread");
	usleep(100000);                         /* (the thread has read the item as it was) */
	smem_set_u32(item_at + SMP2P_AT_VALUE(0), DSP_READY | DSP_FATAL);
	WAIT_FOR(logged("THE AUDIO DSP SAYS IT HAS GIVEN UP"), 2000);
	CHECK(logged("THE AUDIO DSP SAYS IT HAS GIVEN UP"), "the link's thread sees it: %s", log_text);

	sender = send_begun(CHANNEL_QRTR, 0x40);
	pthread_join(sender, NULL);
	CHECK(sending.error == ENOTCONN, "a message to a DSP that has given up is not sent: %d", sending.error);
	CHECK(sending.took_ms < 300, "and not waited for: %llu ms", (unsigned long long)sending.took_ms);

	began = mach_absolute_time();
	answered = hakios_adsp_apr(APR_SVC_ADSP_CORE, 0, 0, AVCS_CMD_ADSP_EVENT_GET_STATE, NULL, 0, 5000, NULL);
	CHECK(!answered && mach_absolute_time() - began < 300000000ull, "a question over APR is not waited on: %llu ms",
	    (unsigned long long)(mach_absolute_time() - began) / 1000000);
	link_stop();
	CHECK(!link_runs && !glink.up, "the link is down, its thread ended");
}

/* what the DSP writes -- its last words, its entries' names, the channels it opens -- reaches the log as text */
static void
dsp_text_filtered(void)
{
	static const char words[] = "fatal\x1b[2J\r\nerr:\x07";
	static const char channel[] = "\x1b[31mDIAG\x07";
	struct smp2p item = { .magic = SMP2P_MAGIC, .version = 1, .local = SMEM_ADSP, .remote = SMEM_US, .total = 16, .valid = 2 };

	phone();
	shared_memory();
	smem_item_made(ITEM_CRASH_REASON, words, sizeof(words));
	show_crash_reason();
	CHECK(logged("\"fatal?[2J??err:?\""), "the last words, every byte that is not text a '?': %s", log_text);

	memcpy(item.entry[0].name, "slave-kernel", 12);
	memcpy(item.entry[1].name, "\x1b]0;owned\x07\x1b[Kabc", 16);    /* (no zero: sixteen bytes of name) */
	show_words("the DSP's item", &item);
	CHECK(logged("slave-kernel = 0;") && logged(" ?]0;owned??[Kabc = 0;"), "the entries' names: %s", log_text);

	glink_queues();
	dsp_opens(9, channel, sizeof(channel));
	CHECK(step_queues(), "step 8 reads the DSP's queue");
	CHECK(logged("open 9 0xb ?[31mDIAG?"), "a channel's name in the DSP's queue: %s", log_text);
	link_taken_up();
	pump();
	CHECK(logged("the DSP opens \"?[31mDIAG?\" as its channel 9: left unanswered"), "a channel nobody here speaks: %s", log_text);
	CHECK(log_printable(), "nothing but text in the log");
}

/* the DSP's QRTR hello, from its node's control port to ours, on its channel `theirs' into our first intent */
static void
dsp_hello(uint16_t theirs)
{
	struct {
		struct qrtr_header header;
		struct qrtr_control control;
	} hello = { { 1, QRTR_HELLO, 5, QRTR_CONTROL, 0, sizeof(struct qrtr_control), QRTR_US, QRTR_CONTROL }, { QRTR_HELLO } };

	dsp_sends(theirs, 1, &hello, sizeof(hello));
}

/*
 * The DSP closes "IPCRTR" and opens it again -- the driver takes it up afresh, our open and our intents again --
 * and its router, on a channel new to it, says hello again, as it did on the first: that hello is answered as the
 * first was. Left unanswered, the DSP's router never takes us for a node that is there, and tells nothing more.
 */
static void
qrtr_hello_again(void)
{
	uint32_t intent[2] = { 0x800, 9 };
	unsigned counts[16] = { 0 }, answered = 0;
	thread_t thread;

	phone();
	shared_memory();
	glink_queues();
	link_taken_up();
	link_wanted = link_runs = true;
	CHECK(kernel_thread_start(link_thread, NULL, &thread) == KERN_SUCCESS, "the link's thread");
	for (uint16_t session = 0; session < 2; session++) {
		uint16_t theirs = (uint16_t)(5 + session);

		channel_opened(CHANNEL_QRTR, theirs);
		dsp_says(GLINK_INTENT, theirs, 1, intent, sizeof(intent));
		dsp_hello(theirs);
		for (unsigned waited = 0; counts[GLINK_DATA] == 0 && waited < 2000; waited += 5) {
			usleep(5000);
			dsp_reads(counts);
		}
		CHECK(counts[GLINK_DATA] == 1, "session %u: the DSP's hello answered: %u data", session, counts[GLINK_DATA]);
		answered += counts[GLINK_DATA];
		counts[GLINK_DATA] = 0;
		dsp_says(GLINK_CLOSE, theirs, 0, NULL, 0);
		WAIT_FOR(!glink.channel[CHANNEL_QRTR].open, 1000);
		dsp_reads(counts);
		CHECK(counts[GLINK_CLOSE] == 1, "session %u: closed from our side too", session);
		dsp_says(GLINK_CLOSE_ACK, (uint16_t)glink.channel[CHANNEL_QRTR].ours, 0, NULL, 0);
	}
	CHECK(answered == 2, "both hellos answered: %u", answered);
	CHECK(qrtr_hellos == 2, "two hellos heard: %u", qrtr_hellos);
	link_stop();
	CHECK(!link_runs, "the link's thread ended");
}

/*
 * The DSP tells of an intent of its again, under the number of one we know (its size now another): the one we
 * know is that intent, told anew, not a second beside it -- even when a place before it is free, the DSP having
 * taken back another intent. Kept twice, the old size stays, and a message too long for the intent as it is now
 * goes into it: the DSP drops it.
 */
static void
intent_told_again(void)
{
	uint32_t two[4] = { 0x100, 5, 0x1000, 6 }, again[2] = { 0x80, 6 };
	unsigned counts[16] = { 0 }, known = 0;
	pthread_t thread;

	phone();
	shared_memory();
	glink_queues();
	link_taken_up();
	channel_opened(CHANNEL_APR, 4);
	dsp_says(GLINK_INTENT, 4, 2, two, sizeof(two));
	dsp_says(GLINK_DONE, 4, 5, NULL, 0);                                   /* (its intent 5 taken back) */
	dsp_says(GLINK_INTENT, 4, 1, again, sizeof(again));                    /* (its intent 6, of 0x80 bytes now) */
	pump();
	for (unsigned n = 0; n < sizeof(glink.channel[CHANNEL_APR].their_intents) / sizeof(glink.channel[CHANNEL_APR].their_intents[0]);
	    n++) {
		known += glink.channel[CHANNEL_APR].their_intents[n].there;
	}
	CHECK(known == 1, "one intent of the DSP's known: %u", known);

	thread = send_begun(CHANNEL_APR, 0x200);
	for (unsigned waited = 0; counts[GLINK_INTENT_REQUEST] == 0 && counts[GLINK_DATA] == 0 && waited < 2000; waited += 5) {
		usleep(5000);
		dsp_reads(counts);
	}
	CHECK(counts[GLINK_DATA] == 0, "nothing sent into intent %u, of 0x80 bytes now", last_of[GLINK_DATA].param2);
	CHECK(counts[GLINK_INTENT_REQUEST] == 1, "an intent asked for instead");
	dsp_says(GLINK_INTENT_REQUEST_ACK, 4, 0, NULL, 0);
	pthread_join(thread, NULL);
	CHECK(sending.error == ENOBUFS, "and not sent when the DSP refuses it: %d", sending.error);
}

/* read all GLINK_DATA payloads queued by the driver into out[max_pkts][512], returning how many */
static unsigned
dsp_read_data_packets(uint8_t out[][512], uint32_t out_len[], unsigned max_pkts)
{
	uint32_t head;
	unsigned n = 0;

	lck_mtx_lock(&glink_lock);
	head = smem_u32(descriptor_at + GLINK_OUR_HEAD);
	while (ours_read != head) {
		struct glink_message message;
		uint32_t words[2] = { 0, 0 };

		glink_queue_peek(smem_bytes + ours_at, QUEUE_BYTES, ours_read, 0, &message, sizeof(message));
		if (message.command == GLINK_DATA) {
			glink_queue_peek(smem_bytes + ours_at, QUEUE_BYTES, ours_read, 8, words, sizeof(words));
			if (n < max_pkts) {
				uint32_t take = words[0] < 512 ? words[0] : 512;
				glink_queue_peek(smem_bytes + ours_at, QUEUE_BYTES, ours_read, 16, out[n], take);
				out_len[n] = take;
				n++;
			}
		}
		ours_read = glink_queue_after(ours_read, (uint32_t)glink_message_length(&message, words[0]), QUEUE_BYTES);
	}
	smem_set_u32(descriptor_at + GLINK_OUR_TAIL, ours_read);
	lck_mtx_unlock(&glink_lock);
	return n;
}

/*
 * SERVREG_LOC (service 64, instance 257) on ADSP's QRTR link:
 *  - announced via QRTR_NEW_SERVER immediately after QRTR_HELLO,
 *  - answered on QRTR_NEW_LOOKUP (followed by the empty terminating QRTR_NEW_SERVER),
 *  - answers SERVREG_GET_DOMAIN_LIST (0x21) for "tms/servreg" (including msm/modem/root_pd inst 180
 *    and ADSP PDs inst 74) and "avs/audio" (msm/adsp/audio_pd inst 74),
 *  - cleaned up cleanly on link_stop().
 */
static void
qrtr_servreg_locator(void)
{
	uint32_t intents[16];
	uint8_t pkts[8][512];
	uint32_t lens[8];
	unsigned got;
	uint32_t srv_port;
	thread_t thread;

	phone();
	shared_memory();
	glink_queues();
	link_taken_up();
	/* Populate Garnet PD table and open SERVREG_LOC port before the link thread processes HELLO */
	servreg_add("tms/servreg", "msm/modem/root_pd", 180u);
	servreg_add("gps/gps_service", "msm/modem/root_pd", 180u);
	servreg_add("avs/audio", "msm/adsp/audio_pd", 74u);
	servreg_add("tms/servreg", "msm/adsp/audio_pd", 74u);
	servreg_add("tms/servreg", "msm/adsp/root_pd", 74u);
	servreg_add("tms/servreg", "msm/adsp/sensor_pd", 74u);
	servreg_start();
	CHECK(servreg_port != NULL && our_servers[0].service == SERVREG_SERVICE &&
	    our_servers[0].instance == SERVREG_INSTANCE && our_servers[0].port == servreg_port->number,
	    "SERVREG_LOC registered on our_servers[0]");
	srv_port = servreg_port->number;

	link_wanted = link_runs = true;
	CHECK(kernel_thread_start(link_thread, NULL, &thread) == KERN_SUCCESS, "the link's thread");
	channel_opened(CHANNEL_QRTR, 5);
	for (unsigned i = 0; i < 8; i++) {
		intents[i * 2] = 0x800;
		intents[i * 2 + 1] = 10 + i;
	}
	dsp_says(GLINK_INTENT, 5, 8, intents, sizeof(intents));

	/* 1. HELLO -> driver must send QRTR_HELLO + QRTR_NEW_SERVER(64, 257, QRTR_US, srv_port) */
	dsp_hello(5);
	got = 0;
	for (unsigned waited = 0; got < 2 && waited < 2000; waited += 5) {
		usleep(5000);
		got += dsp_read_data_packets(pkts + got, lens + got, 8 - got);
	}
	CHECK(got == 2, "HELLO produces HELLO + NEW_SERVER: got %u", got);
	if (got >= 2) {
		struct qrtr_header h0, h1;
		struct qrtr_control c1;
		memcpy(&h0, pkts[0], sizeof(h0));
		memcpy(&h1, pkts[1], sizeof(h1));
		memcpy(&c1, pkts[1] + sizeof(h1), sizeof(c1));
		CHECK(h0.type == QRTR_HELLO, "first packet is HELLO (%u)", h0.type);
		CHECK(h1.type == QRTR_NEW_SERVER && c1.command == QRTR_NEW_SERVER &&
		    c1.words[0] == SERVREG_SERVICE && c1.words[1] == SERVREG_INSTANCE &&
		    c1.words[2] == QRTR_US && c1.words[3] == srv_port,
		    "second packet announces SERVREG_LOC (%u, %u, %u, %u)",
		    c1.words[0], c1.words[1], c1.words[2], c1.words[3]);
	}

	/* 2. NEW_LOOKUP for service 64 -> matching NEW_SERVER + empty terminating NEW_SERVER */
	{
		struct {
			struct qrtr_header header;
			struct qrtr_control control;
		} lookup = {
			{ 1, QRTR_NEW_LOOKUP, 5, QRTR_CONTROL, 0, sizeof(struct qrtr_control), QRTR_US, QRTR_CONTROL },
			{ QRTR_NEW_LOOKUP, { SERVREG_SERVICE, 0, 0, 0 } }
		};
		dsp_sends(5, 2, &lookup, sizeof(lookup));
	}
	got = 0;
	for (unsigned waited = 0; got < 2 && waited < 2000; waited += 5) {
		usleep(5000);
		got += dsp_read_data_packets(pkts + got, lens + got, 8 - got);
	}
	CHECK(got == 2, "NEW_LOOKUP returns match + terminator: got %u", got);
	if (got >= 2) {
		struct qrtr_control c0, c1;
		memcpy(&c0, pkts[0] + sizeof(struct qrtr_header), sizeof(c0));
		memcpy(&c1, pkts[1] + sizeof(struct qrtr_header), sizeof(c1));
		CHECK(c0.command == QRTR_NEW_SERVER && c0.words[0] == SERVREG_SERVICE && c0.words[3] == srv_port,
		    "lookup match has service 64 and port %u", srv_port);
		CHECK(c1.command == QRTR_NEW_SERVER && c1.words[0] == 0 && c1.words[3] == 0,
		    "lookup terminator is empty NEW_SERVER");
	}

	/* 3. SERVREG_GET_DOMAIN_LIST for "tms/servreg" -> 4 domains including msm/modem/root_pd (180) */
	{
		const char *svc = "tms/servreg";
		uint16_t slen = (uint16_t)strlen(svc);
		uint8_t msg[sizeof(struct qrtr_header) + 64] = { 0 };
		struct qrtr_header hdr = { 1, QRTR_DATA, 5, 0x100, 0, (uint32_t)(7 + 3 + slen), QRTR_US, srv_port };
		uint8_t *q = msg + sizeof(hdr);
		memcpy(msg, &hdr, sizeof(hdr));
		q[0] = ADSP_QMI_REQUEST;
		q[1] = 0x11; q[2] = 0x00;
		q[3] = SERVREG_GET_DOMAIN_LIST; q[4] = 0x00;
		q[5] = (uint8_t)(3 + slen); q[6] = 0x00;
		q[7] = 0x01; q[8] = (uint8_t)slen; q[9] = 0x00;
		memcpy(q + 10, svc, slen);
		dsp_sends(5, 3, msg, (uint32_t)(sizeof(hdr) + 10 + slen));
	}
	got = 0;
	for (unsigned waited = 0; got < 1 && waited < 2000; waited += 5) {
		usleep(5000);
		got += dsp_read_data_packets(pkts + got, lens + got, 8 - got);
	}
	CHECK(got == 1, "SERVREG_GET_DOMAIN_LIST(tms/servreg) answered: got %u", got);
	if (got >= 1) {
		struct qrtr_header rh;
		const uint8_t *q;
		uint16_t tsz = 0;
		const uint8_t *cnt_tlv, *list_tlv;
		memcpy(&rh, pkts[0], sizeof(rh));
		q = pkts[0] + sizeof(rh);
		CHECK(rh.type == QRTR_DATA && rh.to_node == 5 && rh.to_port == 0x100 && q[0] == ADSP_QMI_RESPONSE &&
		    q[3] == SERVREG_GET_DOMAIN_LIST, "valid QMI SERVREG response header");
		cnt_tlv = adsp_qmi_tlv(q, rh.size, 0x10, &tsz);
		CHECK(cnt_tlv != NULL && tsz == 2 && cnt_tlv[0] == 4 && cnt_tlv[1] == 0,
		    "tms/servreg returns 4 domains");
		list_tlv = adsp_qmi_tlv(q, rh.size, 0x12, &tsz);
		CHECK(list_tlv != NULL && list_tlv[0] == 4, "domain list TLV has 4 entries");
		if (list_tlv != NULL && tsz > 20) {
			/* First entry is msm/modem/root_pd (17 bytes) followed by LE32 instance 180 */
			uint8_t dlen = list_tlv[1];
			uint32_t inst = 0;
			memcpy(&inst, list_tlv + 2 + dlen, 4);
			CHECK(dlen == 17 && memcmp(list_tlv + 2, "msm/modem/root_pd", 17) == 0 && inst == 180u,
			    "first domain is msm/modem/root_pd inst 180 (got dlen=%u inst=%u)", dlen, inst);
		}
	}

	/* 4. SERVREG_GET_DOMAIN_LIST for "avs/audio" -> 1 domain (msm/adsp/audio_pd, inst 74) */
	{
		const char *svc = "avs/audio";
		uint16_t slen = (uint16_t)strlen(svc);
		uint8_t msg[sizeof(struct qrtr_header) + 64] = { 0 };
		struct qrtr_header hdr = { 1, QRTR_DATA, 5, 0x101, 0, (uint32_t)(7 + 3 + slen), QRTR_US, srv_port };
		uint8_t *q = msg + sizeof(hdr);
		memcpy(msg, &hdr, sizeof(hdr));
		q[0] = ADSP_QMI_REQUEST;
		q[1] = 0x12; q[2] = 0x00;
		q[3] = SERVREG_GET_DOMAIN_LIST; q[4] = 0x00;
		q[5] = (uint8_t)(3 + slen); q[6] = 0x00;
		q[7] = 0x01; q[8] = (uint8_t)slen; q[9] = 0x00;
		memcpy(q + 10, svc, slen);
		dsp_sends(5, 4, msg, (uint32_t)(sizeof(hdr) + 10 + slen));
	}
	got = 0;
	for (unsigned waited = 0; got < 1 && waited < 2000; waited += 5) {
		usleep(5000);
		got += dsp_read_data_packets(pkts + got, lens + got, 8 - got);
	}
	CHECK(got == 1, "SERVREG_GET_DOMAIN_LIST(avs/audio) answered: got %u", got);
	if (got >= 1) {
		struct qrtr_header rh;
		const uint8_t *q, *cnt_tlv, *list_tlv;
		uint16_t tsz = 0;
		memcpy(&rh, pkts[0], sizeof(rh));
		q = pkts[0] + sizeof(rh);
		cnt_tlv = adsp_qmi_tlv(q, rh.size, 0x10, &tsz);
		CHECK(cnt_tlv != NULL && tsz == 2 && cnt_tlv[0] == 1, "avs/audio returns 1 domain");
		list_tlv = adsp_qmi_tlv(q, rh.size, 0x12, &tsz);
		if (list_tlv != NULL && tsz > 20) {
			uint8_t dlen = list_tlv[1];
			uint32_t inst = 0;
			memcpy(&inst, list_tlv + 2 + dlen, 4);
			CHECK(dlen == 17 && memcmp(list_tlv + 2, "msm/adsp/audio_pd", 17) == 0 && inst == 74u,
			    "domain is msm/adsp/audio_pd inst 74 (got dlen=%u inst=%u)", dlen, inst);
		}
	}

	link_stop();
	CHECK(!link_runs && servreg_port == NULL && our_servers[0].port == 0,
	    "link_stop closes servreg_port and clears our_servers");
}

static void
qrtr_cross_dsp_bridge(void)
{
	uint32_t intents[16];
	uint8_t pkts[16][512];
	uint32_t lens[16];
	unsigned got;
	thread_t thread;

	mock_mpss_bridge_reset();
	mock_mpss_has_servreg66 = true;
	phone();
	shared_memory();
	glink_queues();
	link_taken_up();
	link_wanted = link_runs = true;
	CHECK(kernel_thread_start(link_thread, NULL, &thread) == KERN_SUCCESS, "the link's thread");

	channel_opened(CHANNEL_QRTR, 5);
	for (unsigned i = 0; i < 8; i++) {
		intents[i * 2] = 0x800;
		intents[i * 2 + 1] = 10 + i;
	}
	dsp_says(GLINK_INTENT, 5, 8, intents, sizeof(intents));
	dsp_hello(5);

	/* 1. On ADSP HELLO: expect AP HELLO + bridged MPSS 66:180 NEW_SERVER */
	got = 0;
	for (unsigned waited = 0; got < 2 && waited < 2000; waited += 5) {
		usleep(5000);
		got += dsp_read_data_packets(pkts + got, lens + got, 16 - got);
	}
	CHECK(mock_mpss_replay_calls == 1u, "MPSS replay called once on ADSP HELLO (got %u)", mock_mpss_replay_calls);
	{
		bool saw_mpss_66 = false;
		for (unsigned i = 0; i < got; i++) {
			struct qrtr_header h;
			struct qrtr_control c;
			if (lens[i] >= sizeof(h) + sizeof(c)) {
				memcpy(&h, pkts[i], sizeof(h));
				memcpy(&c, pkts[i] + sizeof(h), sizeof(c));
				if (h.type == QRTR_NEW_SERVER && c.words[0] == 66u &&
				    c.words[2] == HAKIOS_QRTR_NODE_MPSS && c.words[3] == 1u) {
					saw_mpss_66 = true;
				}
			}
		}
		CHECK(saw_mpss_66, "ADSP received bridged MPSS 66:180 NEW_SERVER after HELLO");
	}

	/* 2. ADSP announces its own SERVREG_NOTIF 66:74 at node 5 port 2 -> forwarded to MPSS */
	{
		struct {
			struct qrtr_header h;
			struct qrtr_control c;
		} msg = {
			{ 1, QRTR_NEW_SERVER, HAKIOS_QRTR_NODE_ADSP, QRTR_CONTROL, 0, sizeof(struct qrtr_control), QRTR_US, QRTR_CONTROL },
			{ QRTR_NEW_SERVER, { 66u, (74u << 8) | 1u, HAKIOS_QRTR_NODE_ADSP, 2u } }
		};
		dsp_sends(5, 2, &msg, sizeof(msg));
	}
	WAIT_FOR(mock_mpss_rx_count >= 1u, 1000);
	CHECK(mock_mpss_rx_count >= 1u && mock_mpss_rx[0].hdr.type == QRTR_NEW_SERVER &&
	    mock_mpss_rx[0].hdr.to_node == HAKIOS_QRTR_NODE_MPSS,
	    "ADSP NEW_SERVER 66:74 forwarded to MPSS");

	/* 3. ADSP sends QRTR_NEW_LOOKUP for service 66 -> receives bridged 66:180 BEFORE empty terminator */
	{
		struct {
			struct qrtr_header h;
			struct qrtr_control c;
		} msg = {
			{ 1, QRTR_NEW_LOOKUP, HAKIOS_QRTR_NODE_ADSP, 0x200, 0, sizeof(struct qrtr_control), QRTR_US, QRTR_CONTROL },
			{ QRTR_NEW_LOOKUP, { 66u, 0u, 0u, 0u } }
		};
		dsp_sends(5, 3, &msg, sizeof(msg));
	}
	got = 0;
	for (unsigned waited = 0; got < 2 && waited < 2000; waited += 5) {
		usleep(5000);
		got += dsp_read_data_packets(pkts + got, lens + got, 16 - got);
	}
	CHECK(mock_mpss_lookup_calls == 1u && got >= 2u, "NEW_LOOKUP(66) returned bridged + terminator (got %u)", got);
	if (got >= 2u) {
		struct qrtr_control c0, c1;
		memcpy(&c0, pkts[0] + sizeof(struct qrtr_header), sizeof(c0));
		memcpy(&c1, pkts[1] + sizeof(struct qrtr_header), sizeof(c1));
		CHECK(c0.words[0] == 66u && c0.words[2] == HAKIOS_QRTR_NODE_MPSS &&
		    c1.words[0] == 0u && c1.words[2] == 0u && c1.words[3] == 0u,
		    "bridged 66:180 arrived strictly before empty NEW_SERVER terminator");
	}

	/* 4. ADSP sends QRTR_DATA to MPSS (node 0, port 1) with confirm=1 -> forwarded verbatim */
	{
		uint8_t raw[sizeof(struct qrtr_header) + 8] = { 0 };
		struct qrtr_header h = { 1, QRTR_DATA, HAKIOS_QRTR_NODE_ADSP, 0x210, 1, 8, HAKIOS_QRTR_NODE_MPSS, 1 };
		memcpy(raw, &h, sizeof(h));
		memcpy(raw + sizeof(h), "ADSP2MDM", 8);
		dsp_sends(5, 4, raw, sizeof(raw));
	}
	WAIT_FOR(mock_mpss_rx_count >= 2u, 1000);
	CHECK(mock_mpss_rx_count >= 2u && mock_mpss_rx[1].hdr.type == QRTR_DATA &&
	    mock_mpss_rx[1].hdr.from_node == HAKIOS_QRTR_NODE_ADSP && mock_mpss_rx[1].hdr.from_port == 0x210u &&
	    mock_mpss_rx[1].hdr.to_node == HAKIOS_QRTR_NODE_MPSS && mock_mpss_rx[1].hdr.to_port == 1u &&
	    mock_mpss_rx[1].hdr.confirm == 1u && mock_mpss_rx[1].hdr.size == 8u &&
	    memcmp(mock_mpss_rx[1].data, "ADSP2MDM", 8) == 0,
	    "ADSP -> MPSS QRTR_DATA forwarded with intact headers, confirm, and payload");

	/* 5. Inbound MPSS -> ADSP QRTR_DATA via hakios_adsp_qrtr_forward() drains onto ADSP IPCRTR */
	{
		struct hakios_qrtr_bridge_pkt bpkt = {
			.type = QRTR_DATA,
			.from_node = HAKIOS_QRTR_NODE_MPSS,
			.from_port = 0x333u,
			.confirm = 1u,
			.to_node = HAKIOS_QRTR_NODE_ADSP,
			.to_port = 2u,
			.size = 8u,
		};
		CHECK(hakios_adsp_qrtr_forward(&bpkt, "MDM2ADSP") == 0, "hakios_adsp_qrtr_forward queued MPSS->ADSP packet");
	}
	got = 0;
	for (unsigned waited = 0; got < 1 && waited < 2000; waited += 5) {
		usleep(5000);
		got += dsp_read_data_packets(pkts + got, lens + got, 16 - got);
	}
	CHECK(got >= 1u, "ADSP received bridged MPSS->ADSP QRTR_DATA");
	if (got >= 1u) {
		struct qrtr_header h;
		memcpy(&h, pkts[0], sizeof(h));
		CHECK(h.type == QRTR_DATA && h.from_node == HAKIOS_QRTR_NODE_MPSS && h.from_port == 0x333u &&
		    h.to_node == HAKIOS_QRTR_NODE_ADSP && h.to_port == 2u && h.confirm == 1u &&
		    h.size == 8u && memcmp(pkts[0] + sizeof(h), "MDM2ADSP", 8) == 0,
		    "MPSS -> ADSP QRTR_DATA delivered with intact headers, confirm, and payload");
	}

	/* 6. Replay & lookup of ADSP's registered 66:74 server back to MPSS */
	{
		unsigned before = mock_mpss_rx_count;
		unsigned replayed = hakios_adsp_qrtr_replay_servers(HAKIOS_QRTR_NODE_MPSS);
		unsigned looked = hakios_adsp_qrtr_lookup_servers(HAKIOS_QRTR_NODE_MPSS, 66u, 0u);
		CHECK(replayed >= 1u && looked == 1u && mock_mpss_rx_count == before + replayed + 1u,
		    "ADSP replay (%u) and lookup (%u) emitted 66:74 to MPSS", replayed, looked);
	}

	link_stop();
	CHECK(!link_runs, "link_stop cleanly stopped bridge");
}

static void
smem_toc_xpu_guard(void)
{
	/*
	 * Verify hakios_adsp_smem_cross_dsp_telemetry() NEVER reads XPU-protected
	 * remote-only partitions such as (1,2) MPSS<->ADSP or (7,2) WPSS<->ADSP.
	 * We mark the (1,2) partition PROT_NONE so any accidental read SIGSEGVs immediately.
	 */
	phone();
	shared_memory();
	smem_partition_at(0x50000, 0x10000, 1u, 2u);            /* MPSS <-> ADSP (XPU-protected) */
	smem_partition_at(0x60000, 0x10000, 0u, 1u);            /* APPS <-> MPSS (AP-accessible) */
	smem_partition_at(0x70000, 0x10000, 7u, 2u);            /* WPSS <-> ADSP (XPU-protected) */
	smem_partition_at(0x80000, 0x10000, SMEM_GLOBAL, SMEM_GLOBAL);

	CHECK(smem_host_accessible(0u, 2u), "AP<->ADSP (0,2) is AP-accessible");
	CHECK(smem_host_accessible(0u, 1u), "AP<->MPSS (0,1) is AP-accessible");
	CHECK(smem_host_accessible(0u, 5u), "AP<->CDSP (0,5) is AP-accessible");
	CHECK(smem_host_accessible(SMEM_GLOBAL, SMEM_GLOBAL), "global (0xfffe,0xfffe) is accessible");
	CHECK(!smem_host_accessible(1u, 2u), "MPSS<->ADSP (1,2) is NOT AP-accessible");
	CHECK(!smem_host_accessible(7u, 2u), "WPSS<->ADSP (7,2) is NOT AP-accessible");
	CHECK(!smem_host_accessible(13u, 2u), "SLPI<->ADSP (13,2) is NOT AP-accessible");
	CHECK(!smem_host_accessible(0xffffu, 0xffffu), "sentinel (0xffff,0xffff) is NOT AP-accessible");

	/* Guard (1,2) and (7,2) pages with PROT_NONE so any dereference crashes the test. */
	CHECK(mprotect(smem_bytes + 0x50000, 0x10000, PROT_NONE) == 0, "mprotect (1,2) PROT_NONE");
	CHECK(mprotect(smem_bytes + 0x70000, 0x10000, PROT_NONE) == 0, "mprotect (7,2) PROT_NONE");

	hakios_adsp_smem_cross_dsp_telemetry("unit");

	/* Restore permissions before exit. */
	(void)mprotect(smem_bytes + 0x50000, 0x10000, PROT_READ | PROT_WRITE);
	(void)mprotect(smem_bytes + 0x70000, 0x10000, PROT_READ | PROT_WRITE);
}

static const struct {
	const char *name;
	void (*run)(void);
} scenarios[] = {
	{ "intent_answer_own_channel", intent_answer_own_channel },
	{ "intent_told_again", intent_told_again },
	{ "dsp_gives_up", dsp_gives_up },
	{ "dsp_text_filtered", dsp_text_filtered },
	{ "qrtr_hello_again", qrtr_hello_again },
	{ "qrtr_servreg_locator", qrtr_servreg_locator },
	{ "qrtr_cross_dsp_bridge", qrtr_cross_dsp_bridge },
	{ "smem_toc_xpu_guard", smem_toc_xpu_guard },
};

int
main(int argc, char **argv)
{
	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			if (freopen("/dev/null", "w", stdout) == NULL) {
				return 2;
			}
			scenarios[i].run();
			fprintf(stderr, "%-24s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
