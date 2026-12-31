/*
 * The modem's bring-up and its link (drivers/board/mpss.c), compiled as it is into a host program, its parts that
 * need no TrustZone and no running modem called one at a time: against a model of the doorbells (IPCC) and of the
 * shared memory with GLINK's queues in it, the modem's side of them played by the test, and its QMI answers handed
 * to the driver's receivers as the link's thread hands them on. What is tested: the modem's QRTR hello on "IPCRTR"
 * closed and opened again is answered, as the first one was; an intent of the modem's told again is known once, at
 * its new size; a packet too long for our intent is dropped whole -- its last piece is not handed on as a datagram
 * of its own -- and the intent given back; a late answer to an INIT_DRIVER sent before is not taken for the answer
 * to the one sent last; and a request for the modem's files with an empty list of pieces reads nothing past it.
 *
 *   mpss_driver_test SCENARIO      one scenario a process: the driver keeps its state in statics
 */
#include <unistd.h>

#include "fakekernel.h"

extern char log_text[];

/* ---- the SoC's blocks, at the driver's built-in addresses ------------------------------------------------- */

#define IPCC_AT         0x00408000u
#define SMEM_BYTES      0x200000u

/* IPCC: the doorbells recorded, the one at the front named until it is cleared */
static uint32_t pending[16];
static unsigned pending_count;
static uint32_t ipcc_sent[16];
static unsigned ipcc_sent_count;

static uint8_t *smem_bytes;                     /* the shared memory: the driver reads it as memory and through rd() */

static bool
in_smem(vm_offset_t address)
{
	return smem_bytes != NULL && address >= (vm_offset_t)smem_bytes && address < (vm_offset_t)smem_bytes + SMEM_BYTES;
}

static uint8_t *ipa_mock_buf;
static vm_size_t ipa_mock_size;

uint32_t
hakios_test_rd(vm_offset_t address)
{
	uint32_t value;

	if (ipa_mock_buf != NULL && address >= (vm_offset_t)ipa_mock_buf && address + 4 <= (vm_offset_t)ipa_mock_buf + ipa_mock_size) {
		memcpy(&value, (const void *)address, 4);
		return value;
	}
	if (in_smem(address)) {
		memcpy(&value, (const void *)address, 4);
		return value;
	}
	if (address == IPCC_AT + 0x10) {                                /* (IPCC_RECEIVED) */
		return pending_count ? pending[0] : 0xffffffffu;
	}
	return 0;
}

void
hakios_test_wr(vm_offset_t address, uint32_t value)
{
	if (ipa_mock_buf != NULL && address >= (vm_offset_t)ipa_mock_buf && address + 4 <= (vm_offset_t)ipa_mock_buf + ipa_mock_size) {
		memcpy((void *)address, &value, 4);
		return;
	}
	if (in_smem(address)) {
		memcpy((void *)address, &value, 4);
		return;
	}
	if (address == IPCC_AT + 0x0c) {                                /* (IPCC_SEND) */
		if (ipcc_sent_count < 16) {
			ipcc_sent[ipcc_sent_count++] = value;
		}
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
static unsigned io_unmaps;
void ml_io_unmap(vm_offset_t address __unused, vm_size_t size __unused) { io_unmaps++; }

static unsigned q6ss_maps;
static unsigned rpmh_stats_maps;
static uint8_t *pm_mock_buf;
static vm_size_t pm_mock_size;

vm_offset_t
ml_io_map_unmappable(vm_offset_t phys, vm_size_t size, unsigned int flags __unused)
{
	if (phys == 0x04080000u) {
		q6ss_maps++;
		return 0;
	}
	if (phys == 0x0c3f0000u) {
		rpmh_stats_maps++;
		return 0;
	}
	if (pm_mock_buf != NULL && size == pm_mock_size) {
		return (vm_offset_t)pm_mock_buf;
	}
	return size == SMEM_BYTES ? (vm_offset_t)smem_bytes : 0;
}

uint64_t kvtophys(vm_offset_t va) { return va; }
void FlushPoC_DcacheRegion(vm_offset_t va __unused, size_t length __unused) { }

/* (what mpss.c calls elsewhere: these scenarios reach none of it, or nothing of it that answers) */
struct fake_lock hakios_aop_mailbox_lock = { PTHREAD_MUTEX_INITIALIZER }, hakios_smem_alloc_lock = { PTHREAD_MUTEX_INITIALIZER };
struct fake_lock hakios_rsc_lock = { PTHREAD_MUTEX_INITIALIZER }, hakios_smmu_lock = { PTHREAD_MUTEX_INITIALIZER };
const uint8_t *hakios_image_file(const char *dir __unused, const char *name __unused, uint64_t *size __unused, int *disk __unused)
{
	return NULL;
}
static int (*test_ufs_read_hook)(const char *name, uint64_t offset, uint8_t *to, uint64_t size, uint64_t *whole);
int hakios_ufs_read_partition(const char *name, uint64_t offset, uint8_t *to, uint64_t size, uint64_t *whole)
{
	if (test_ufs_read_hook != NULL) {
		return test_ufs_read_hook(name, offset, to, size, whole);
	}
	return ENXIO;
}
void hakios_ipa_modem_endpoints(uint32_t *to_modem __unused, uint32_t *from_modem __unused) { }
void hakios_ipa_modem_crashed(void) { }
static unsigned cell_v6_calls;
static bool cell_v6_last_up;
static uint8_t cell_v6_last_addr[16], cell_v6_last_gw[16], cell_v6_last_dns1[16], cell_v6_last_dns2[16];
static uint8_t cell_v6_last_plen;
static uint32_t cell_v6_last_mtu;
void hakios_cell_session(bool up __unused, uint32_t ip __unused, uint32_t mask __unused, uint32_t gateway __unused,
    uint32_t dns1 __unused, uint32_t dns2 __unused, uint32_t mtu __unused) { }
void hakios_cell_session_v6(bool up, const uint8_t addr[16], uint8_t prefix_len, const uint8_t gw[16],
    const uint8_t dns1[16], const uint8_t dns2[16], uint32_t mtu)
{
	cell_v6_calls++;
	cell_v6_last_up = up;
	cell_v6_last_plen = prefix_len;
	cell_v6_last_mtu = mtu;
	if (addr) memcpy(cell_v6_last_addr, addr, 16); else memset(cell_v6_last_addr, 0, 16);
	if (gw) memcpy(cell_v6_last_gw, gw, 16); else memset(cell_v6_last_gw, 0, 16);
	if (dns1) memcpy(cell_v6_last_dns1, dns1, 16); else memset(cell_v6_last_dns1, 0, 16);
	if (dns2) memcpy(cell_v6_last_dns2, dns2, 16); else memset(cell_v6_last_dns2, 0, 16);
}
bool hakios_ipa_data_setup(void) { return false; }
bool hakios_ipa_data_ready(void) { return false; }
bool hakios_ipa_transmit(uint8_t mux __unused, const void *packet __unused, size_t length __unused) { return false; }
void hakios_ipa_data_stop(bool leaving __unused) { }
void hakios_ipa_status(char *to, size_t size) { if (to != NULL && size != 0) snprintf(to, size, "stopped"); }
void hakios_ipa_rings(char *to, size_t size) { if (to != NULL && size != 0) snprintf(to, size, "rings=0/0"); }
static const struct hakios_board *test_board;
bool hakios_board_has(uint32_t feature __unused) { return true; }
const struct hakios_board *hakios_board(void) { return test_board; }
bool hakios_adsp_is_gpr(void) { return false; }
void loader_return(void) { }

static char *
host_strnstr(const char *s, const char *find, size_t slen)
{
	size_t n = strlen(find);

	for (size_t i = 0; n <= slen && i <= slen - n && s[i] != 0; i++) {
		if (strncmp(s + i, find, n) == 0) {
			return (char *)(uintptr_t)(s + i);
		}
	}
	return NULL;
}

#pragma GCC diagnostic ignored "-Wformat"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wformat-truncation"
#define __offsetof offsetof
#define strnstr host_strnstr
#define trunc_page(x)                   ((x) & ~(vm_offset_t)PAGE_MASK)
#define SYSCTL_STRING(parent, nbr, name, access, ptr, len, descr) extern int fake_unused_string_##name
#define VM_WIMG_IO 2
#define KERNEL 1
#define HAKIOS_MMIO_TEST 1
#include "board/nas.c"
#define get mpss_get
void hakios_haptic_set_ringing(bool ringing __unused) {}
#include "board/mpss.c"

/* the modem's GNSS client (board/loc.c): not opened here, so no session is started or stopped */
int hakios_loc_client_open(struct hakios_loc_client *c __unused, const struct hakios_qrtr_ops *t __unused, void (*changed)(void *, const struct hakios_loc_state *) __unused, void *context __unused) { return ENODEV; }
int hakios_loc_client_start(struct hakios_loc_client *c __unused) { return ENODEV; }
int hakios_loc_client_hint(struct hakios_loc_client *c __unused, const struct hakios_gnss_hint *h __unused) { return ENODEV; }

/* Mock peer ADSP QRTR bridge endpoints for mpss_driver_test */
static struct {
	struct hakios_qrtr_bridge_pkt hdr;
	uint8_t data[256];
} mock_adsp_rx[32];
static unsigned mock_adsp_rx_count;
static unsigned mock_adsp_replay_calls;
static unsigned mock_adsp_lookup_calls;
static bool mock_adsp_has_servreg66;

static void
mock_adsp_bridge_reset(void)
{
	memset(mock_adsp_rx, 0, sizeof(mock_adsp_rx));
	mock_adsp_rx_count = 0;
	mock_adsp_replay_calls = 0;
	mock_adsp_lookup_calls = 0;
	mock_adsp_has_servreg66 = false;
}

int
hakios_adsp_qrtr_forward(const struct hakios_qrtr_bridge_pkt *hdr, const void *data)
{
	if (hdr == NULL || mock_adsp_rx_count >= 32u) {
		return EAGAIN;
	}
	mock_adsp_rx[mock_adsp_rx_count].hdr = *hdr;
	if (data != NULL && hdr->size > 0u) {
		uint32_t n = hdr->size < sizeof(mock_adsp_rx[0].data) ? hdr->size : (uint32_t)sizeof(mock_adsp_rx[0].data);
		memcpy(mock_adsp_rx[mock_adsp_rx_count].data, data, n);
	}
	mock_adsp_rx_count++;
	return 0;
}

unsigned
hakios_adsp_qrtr_replay_servers(uint32_t to_node)
{
	mock_adsp_replay_calls++;
	if (!mock_adsp_has_servreg66) {
		return 0;
	}
	struct qrtr_control ctrl = {
		.command = QRTR_NEW_SERVER,
		.words = { 66u, (74u << 8) | 1u, HAKIOS_QRTR_NODE_ADSP, 2u },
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
	return hakios_mpss_qrtr_forward(&bpkt, &ctrl) == 0 ? 1u : 0u;
}

unsigned
hakios_adsp_qrtr_lookup_servers(uint32_t to_node, uint32_t service, uint32_t instance)
{
	mock_adsp_lookup_calls++;
	if (!mock_adsp_has_servreg66) {
		return 0;
	}
	if (service != 0u && service != 66u) {
		return 0;
	}
	if (instance != 0u && instance != ((74u << 8) | 1u)) {
		return 0;
	}
	struct qrtr_control ctrl = {
		.command = QRTR_NEW_SERVER,
		.words = { 66u, (74u << 8) | 1u, HAKIOS_QRTR_NODE_ADSP, 2u },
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
	return hakios_mpss_qrtr_forward(&bpkt, &ctrl) == 0 ? 1u : 0u;
}

void
hakios_adsp_qrtr_bridge_stats(const char *tag __unused)
{
}
int hakios_loc_client_stop(struct hakios_loc_client *c __unused) { return ENODEV; }
void hakios_loc_client_close(struct hakios_loc_client *c __unused) { }
int hakios_loc_client_xtra_query(struct hakios_loc_client *c __unused) { return ENODEV; }
int hakios_loc_client_xtra_part(struct hakios_loc_client *c __unused, uint32_t total __unused, uint16_t parts __unused,
    uint16_t part __unused, const uint8_t *data __unused, uint16_t size __unused) { return ENODEV; }
#undef get
#undef printf

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)
#define WAIT_FOR(cond, ms) do { for (int waited = 0; !(cond) && waited < (ms); waited += 5) usleep(5000); } while (0)

/* the phone, with the driver's blocks mapped as the first steps leave them, and no pauses */
static void
phone(void)
{
	boot_args = "";
	fake_delay_divisor = 5;
	need(&ipcc);
	pause_ms = 0;
	new_from = ~0u;
	step = 9;
}

/* ---- the shared memory, laid out as a boot loader does (workbench/smem_test.c) ---------------------------- */

#define TABLE           (SMEM_BYTES - 0x1000u)
#define OURS_WITH_MPSS  0x10000u                /* the partition of processors 0 and 1 */

static void
shared_memory(void)
{
	struct smem_table table = { .magic = "$TOC", .version = 1, .count = 1 };
	struct smem_table_entry entry = { .offset = OURS_WITH_MPSS, .size = 0x40000, .host0 = SMEM_US, .host1 = SMEM_MPSS,
		                          .cacheline = 64 };
	struct smem_partition header = { .magic = "$PRT", .host0 = SMEM_US, .host1 = SMEM_MPSS, .size = 0x40000,
		                         .free_uncached = sizeof(header), .free_cached = 0x40000 };

	smem_bytes = aligned_alloc(4096, SMEM_BYTES);
	memset(smem_bytes, 0, SMEM_BYTES);
	memcpy(smem_bytes + TABLE, &table, sizeof(table));
	memcpy(smem_bytes + TABLE + sizeof(table), &entry, sizeof(entry));
	memcpy(smem_bytes + OURS_WITH_MPSS, &header, sizeof(header));
}

/* an item of the partition of us and the modem, `length` bytes, from the bottom; where its bytes are */
static uint32_t
smem_item_made(uint16_t item, uint32_t length)
{
	struct smem_partition header;
	uint32_t padded = (length + 7) & ~7u;
	struct smem_entry entry = { .canary = SMEM_CANARY, .item = item, .size = padded, .padding_data = (uint16_t)(padded - length) };
	uint32_t where;

	memcpy(&header, smem_bytes + OURS_WITH_MPSS, sizeof(header));
	where = OURS_WITH_MPSS + header.free_uncached + sizeof(entry);
	memcpy(smem_bytes + OURS_WITH_MPSS + header.free_uncached, &entry, sizeof(entry));
	header.free_uncached += sizeof(entry) + padded;
	memcpy(smem_bytes + OURS_WITH_MPSS, &header, sizeof(header));
	return where;
}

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

/* GLINK's descriptor and two queues of 8K, found by the driver as step 8 finds them */
#define QUEUE_BYTES     0x2000u
static uint32_t descriptor_at, ours_at, theirs_at, ours_read;

static void
glink_queues(void)
{
	descriptor_at = smem_item_made(ITEM_GLINK_DESCRIPTOR, 32);
	ours_at = smem_item_made(ITEM_GLINK_OUR_QUEUE, QUEUE_BYTES);
	theirs_at = smem_item_made(ITEM_GLINK_THEIR_QUEUE, QUEUE_BYTES);
	CHECK(glink_find(), "the driver finds GLINK's items");
	ours_read = 0;
}

/* a message of the modem's into its queue, padded to eight, and its head moved (under the link's lock: a sender pumps) */
static void
modem_says(uint16_t command, uint16_t param1, uint32_t param2, const void *more, uint32_t more_length)
{
	struct glink_message message = { command, param1, param2 };
	uint32_t head, length = sizeof(message) + more_length, padded = (length + 7) & ~7u;

	lck_mtx_lock(&glink_lock);
	head = smem_u32(descriptor_at + GLINK_THEIR_HEAD);
	for (uint32_t i = 0; i < padded; i++) {
		smem_bytes[theirs_at + (head + i) % QUEUE_BYTES] = i < sizeof(message) ? ((const uint8_t *)&message)[i] :
		    i < length ? ((const uint8_t *)more)[i - sizeof(message)] : 0;
	}
	smem_set_u32(descriptor_at + GLINK_THEIR_HEAD, (head + padded) % QUEUE_BYTES);
	lck_mtx_unlock(&glink_lock);
}

static void
modem_opens(uint16_t channel, const char *name, uint32_t name_length)
{
	char padded[64] = { 0 };

	memcpy(padded, name, name_length);
	modem_says(GLINK_OPEN, channel, name_length, padded, (name_length + 7) & ~7u);
}

/* a piece of a packet of the modem's on its channel into our intent: `length` bytes, `left` still to come after it */
static void
modem_sends(uint16_t command, uint16_t channel, uint32_t intent, const void *data, uint32_t length, uint32_t left)
{
	static uint8_t more[0x1000];
	uint32_t words[2] = { length, left };

	memset(more, 0, sizeof(more));
	memcpy(more, words, sizeof(words));
	if (data != NULL) {
		memcpy(more + 8, data, length);
	}
	modem_says((uint16_t)command, channel, intent, more, 8 + length);
}

/* what the driver makes of it all */
static void
pump(void)
{
	lck_mtx_lock(&glink_lock);
	glink_pump();
	lck_mtx_unlock(&glink_lock);
}

/* our messages the modem has not read yet, read now: how many of each command, and the last of each */
static struct glink_message last_of[16];

static void
modem_reads(unsigned counts[16])
{
	uint32_t head;

	memset(counts, 0, 16 * sizeof(counts[0]));
	lck_mtx_lock(&glink_lock);
	head = smem_u32(descriptor_at + GLINK_OUR_HEAD);
	while (ours_read != head) {
		struct glink_message message;
		uint32_t words[2] = { 0, 0 }, length = sizeof(message);

		for (uint32_t i = 0; i < sizeof(message); i++) {
			((uint8_t *)&message)[i] = smem_bytes[ours_at + (ours_read + i) % QUEUE_BYTES];
		}
		if (message.command == GLINK_DATA) {
			for (uint32_t i = 0; i < sizeof(words); i++) {
				((uint8_t *)words)[i] = smem_bytes[ours_at + (ours_read + 8 + i) % QUEUE_BYTES];
			}
			length = 16 + words[0];
		} else if (message.command == GLINK_OPEN) {
			length += message.param2;
		} else if (message.command == GLINK_INTENT) {
			length += 8 * message.param2;
		}
		counts[message.command & 15]++;
		last_of[message.command & 15] = message;
		ours_read = (ours_read + ((length + 7) & ~7u)) % QUEUE_BYTES;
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

/* "IPCRTR" opened both ways: the modem's open (as its number `theirs') and its acknowledgement of ours */
static void
channel_opened(uint16_t theirs)
{
	unsigned counts[16];

	modem_opens(theirs, glink.channel[CHANNEL_QRTR].name, (uint32_t)strlen(glink.channel[CHANNEL_QRTR].name) + 1);
	pump();
	modem_says(GLINK_OPEN_ACK, (uint16_t)glink.channel[CHANNEL_QRTR].ours, 0, NULL, 0);
	pump();
	modem_reads(counts);
	CHECK(glink.channel[CHANNEL_QRTR].open, "\"IPCRTR\" is open");
}

/* ---- scenarios -------------------------------------------------------------------------------------- */

/* the modem's QRTR hello, from its node's control port to ours, on its channel `theirs' into our first intent */
static void
modem_hello(uint16_t theirs)
{
	struct {
		struct qrtr_header header;
		struct qrtr_control control;
	} hello = { { 1, QRTR_HELLO, 0, QRTR_CONTROL, 0, sizeof(struct qrtr_control), QRTR_US, QRTR_CONTROL }, { QRTR_HELLO } };

	modem_sends(GLINK_DATA, theirs, 1, &hello, sizeof(hello), 0);
}

/*
 * The modem closes "IPCRTR" and opens it again -- the driver takes it up afresh, our open and our intents again --
 * and its router, on a channel new to it, says hello again, as it did on the first: that hello is answered as the
 * first was. Left unanswered, the modem's router never takes us for a node that is there: it tells of no service,
 * and finds none of ours (RMTFS, TFTP: what it waits for before it offers anything).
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

		channel_opened(theirs);
		modem_says(GLINK_INTENT, theirs, 1, intent, sizeof(intent));
		modem_hello(theirs);
		for (unsigned waited = 0; counts[GLINK_DATA] == 0 && waited < 2000; waited += 5) {
			usleep(5000);
			modem_reads(counts);
		}
		CHECK(counts[GLINK_DATA] == 1, "session %u: the modem's hello answered: %u data", session, counts[GLINK_DATA]);
		answered += counts[GLINK_DATA];
		counts[GLINK_DATA] = 0;
		modem_says(GLINK_CLOSE, theirs, 0, NULL, 0);
		WAIT_FOR(!glink.channel[CHANNEL_QRTR].open, 1000);
		modem_reads(counts);
		CHECK(counts[GLINK_CLOSE] == 1, "session %u: closed from our side too", session);
		modem_says(GLINK_CLOSE_ACK, (uint16_t)glink.channel[CHANNEL_QRTR].ours, 0, NULL, 0);
	}
	CHECK(answered == 2, "both hellos answered: %u", answered);
	CHECK(qrtr_hellos == 2, "two hellos heard: %u", qrtr_hellos);
	link_stop();
	CHECK(!link_runs, "the link's thread ended");
}

/* a message sent on "IPCRTR" on a thread of its own, as the QMI clients send from the steps' thread */
static struct {
	uint32_t length;
	int error;
	volatile bool done;
} sending;

static void *
send_thread(void *parameter __unused)
{
	static uint8_t data[0x800];

	sending.error = glink_send(&glink.channel[CHANNEL_QRTR], data, sending.length);
	__atomic_store_n(&sending.done, true, __ATOMIC_RELEASE);
	return NULL;
}

/*
 * The modem tells of an intent of its again, under the number of one we know (its size now another): the one we
 * know is that intent, told anew, not a second beside it -- even when a place before it is free, the modem having
 * taken back another intent. Kept twice, the old size stays, and a message too long for the intent as it is now
 * goes into it: the modem drops it.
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
	channel_opened(4);
	modem_says(GLINK_INTENT, 4, 2, two, sizeof(two));
	modem_says(GLINK_DONE, 4, 5, NULL, 0);                                 /* (its intent 5 taken back) */
	modem_says(GLINK_INTENT, 4, 1, again, sizeof(again));                  /* (its intent 6, of 0x80 bytes now) */
	pump();
	for (unsigned n = 0; n < sizeof(glink.channel[CHANNEL_QRTR].their_intents) / sizeof(glink.channel[CHANNEL_QRTR].their_intents[0]);
	    n++) {
		known += glink.channel[CHANNEL_QRTR].their_intents[n].there;
	}
	CHECK(known == 1, "one intent of the modem's known: %u", known);

	sending.length = 0x200;
	sending.done = false;
	pthread_create(&thread, NULL, send_thread, NULL);
	for (unsigned waited = 0; counts[GLINK_INTENT_REQUEST] == 0 && counts[GLINK_DATA] == 0 && waited < 2000; waited += 5) {
		usleep(5000);
		modem_reads(counts);
	}
	CHECK(counts[GLINK_DATA] == 0, "nothing sent into intent %u, of 0x80 bytes now", last_of[GLINK_DATA].param2);
	CHECK(counts[GLINK_INTENT_REQUEST] == 1, "an intent asked for instead");
	modem_says(GLINK_INTENT_REQUEST_ACK, 4, 0, NULL, 0);
	pthread_join(thread, NULL);
	CHECK(sending.error == ENOBUFS, "and not sent when the modem refuses it: %d", sending.error);
}

/*
 * A packet of the modem's longer than the intent it is sent into (0x800 bytes: our first): the whole of it is
 * dropped -- its first piece, too long, and the last, which would fit, with it: the last is not a datagram of its
 * own, handed on to QRTR as if it were one -- and the intent is given back at its end, as it is after a packet that
 * fits. A packet of one piece too long is given back as well: an intent the modem is never given back is one it
 * never sends into again.
 */
static void
data_too_long(void)
{
	static uint8_t bytes[0xa00];
	unsigned counts[16] = { 0 };

	phone();
	shared_memory();
	glink_queues();
	link_taken_up();
	channel_opened(6);
	CHECK(glink.channel[CHANNEL_QRTR].our_intent_count > 1 && glink.channel[CHANNEL_QRTR].our_intents[0].size == 0x800,
	    "our first intent is of 0x800 bytes: %#x", glink.channel[CHANNEL_QRTR].our_intents[0].size);
	modem_reads(counts);

	memset(bytes, 0x5a, sizeof(bytes));
	modem_sends(GLINK_DATA, 6, 1, bytes, 0x900, 0x100);                    /* (0x900 into 0x800, 0x100 to come) */
	modem_sends(GLINK_DATA_MORE, 6, 1, bytes, 0x100, 0);
	pump();
	CHECK(glink.channel[CHANNEL_QRTR].first == NULL, "nothing of it handed on: a packet of %u bytes",
	    glink.channel[CHANNEL_QRTR].first != NULL ? glink.channel[CHANNEL_QRTR].first->length : 0);
	modem_reads(counts);
	CHECK(counts[GLINK_DONE_REUSE] == 1 && last_of[GLINK_DONE_REUSE].param2 == 1, "the intent given back once: %u",
	    counts[GLINK_DONE_REUSE]);

	modem_sends(GLINK_DATA, 6, 1, bytes, 0x900, 0);                        /* (0x900 into 0x800, in one piece) */
	pump();
	modem_reads(counts);
	CHECK(glink.channel[CHANNEL_QRTR].first == NULL, "nothing of it handed on");
	CHECK(counts[GLINK_DONE_REUSE] == 1 && last_of[GLINK_DONE_REUSE].param2 == 1, "the intent given back: %u",
	    counts[GLINK_DONE_REUSE]);

	modem_sends(GLINK_DATA, 6, 1, bytes, 0x40, 0);                         /* (and a packet that fits, after them) */
	pump();
	CHECK(glink.channel[CHANNEL_QRTR].first != NULL && glink.channel[CHANNEL_QRTR].first->length == 0x40,
	    "a packet that fits is handed on whole, the intent empty before it");
}

/* an answer of the modem's IPA service to INIT_DRIVER, of transaction `transaction`: accepted, or refused */
static void
ipa_answer(uint16_t transaction, bool accepted)
{
	uint8_t answer[14] = { QMI_RESPONSE, (uint8_t)transaction, (uint8_t)(transaction >> 8), IPA_QMI_INIT_DRIVER, 0, 7, 0,
			       2, 4, 0, accepted ? 0 : 1, 0, accepted ? 0 : 3, 0 };

	ipa_client_receive(NULL, 0, 0x30, answer, sizeof(answer));
}

/*
 * The modem's IPA service comes and is asked to initialize its driver (INIT_DRIVER); it goes and comes back, and is
 * asked again. The answer to the first, accepting it, comes late, after the second was sent: it is not the answer to
 * the second, which the modem has not given yet -- the modem is not told that the IPA is all set up on it (the
 * indication INIT_COMPLETE) before its driver has taken the layout it was sent last.
 */
static void
ipa_late_answer(void)
{
	uint16_t first;

	static const uint8_t registration[7] = { QMI_REQUEST, 9, 0, IPA_QMI_INDICATION_REGISTER, 0, 0, 0 };

	phone();
	CHECK(ipa_qmi_start(), "the IPA's two ports");
	ipa_client_server(NULL, true, IPA_QMI_SERVICE, 1, 2, 0, 0x30);
	first = ipa_transaction;
	ipa_client_server(NULL, false, IPA_QMI_SERVICE, 1, 2, 0, 0x30);
	ipa_client_server(NULL, true, IPA_QMI_SERVICE, 1, 2, 0, 0x30);
	CHECK(ipa_transaction != first, "the second INIT_DRIVER is another transaction");
	ipa_host_receive(NULL, 0, 0x31, registration, sizeof(registration));
	CHECK(ipa_indication_wanted, "the modem registers for the indication");
	ipa_answer(first, true);
	CHECK(!ipa_driver_ready && !ipa_indication_sent, "the first's answer is not the second's");
	ipa_answer(ipa_transaction, true);
	CHECK(ipa_driver_ready && ipa_indication_sent, "the second's answer is taken, and the modem told");

	/* a service that is told of again while it is there is asked again: its answer, not the last one's, decides */
	ipa_client_server(NULL, true, IPA_QMI_SERVICE, 1, 2, 0, 0x30);
	CHECK(!ipa_driver_ready, "asked again: nothing of the last answer kept");
	ipa_answer(ipa_transaction, false);
	CHECK(!ipa_driver_ready, "the refusal of the one asked last is what counts");
	ipa_qmi_stop();
}

/*
 * The modem's request to read or write its files with the list of pieces empty (a count of 0, the TLV one byte), the
 * TLV at the end of the datagram: with modem_rmtfs_delay=1 the first request is said aloud before it is served, and
 * what is said of it comes from the first piece -- of which there is none, its bytes past the datagram. Nothing is
 * read past it (the sanitizers would say so), and the request is answered as any other.
 */
static void
rmtfs_no_pieces(void)
{
	static const uint8_t request[] = {
		QMI_REQUEST, 1, 0, RMTFS_RW_IOVEC, 0, 15, 0,
		1, 4, 0, 1, 0, 0, 0,                    /* the caller: file 1 */
		2, 1, 0, 0,                             /* a read */
		3, 1, 0, 0,                             /* no pieces */
	};
	static uint8_t file[4096], window[4096];
	uint8_t *datagram = malloc(sizeof(request));    /* (exactly as long as it is: what is past it, the sanitizers know) */

	phone();
	boot_args = "modem_rmtfs_delay=1";
	rmtfs_files[0].data = file;
	rmtfs_files[0].size = sizeof(file);
	rmtfs_files[0].open = true;
	rmtfs_window = window;
	memcpy(datagram, request, sizeof(request));
	rmtfs_receive(NULL, 0, 0x40, datagram, sizeof(request));
	CHECK(rmtfs_reads == 1, "a read of no pieces, served: %u", rmtfs_reads);
	free(datagram);
}

static void
doorbell_aop_unblock(void)
{
	phone();
	bzero(&doorbell, sizeof(doorbell));
	pending[0] = IPCC_AOP << 16 | 0;
	pending[1] = IPCC_MPSS << 16 | IPCC_GLINK;
	pending[2] = IPCC_MPSS << 16 | IPCC_SMP2P;
	pending[3] = 24u << 16 | 0;             /* Wi-Fi DSP: must be left untouched */
	pending_count = 4;
	doorbells();
	CHECK(doorbell.aop == 1, "stale AOP ring cleared: %u", doorbell.aop);
	CHECK(doorbell.glink == 1, "MPSS GLINK ring surfaced: %u", doorbell.glink);
	CHECK(doorbell.smp2p == 1, "MPSS SMP2P ring surfaced: %u", doorbell.smp2p);
	CHECK(doorbell.other == 1 && doorbell.first_other == (24u << 16 | 0),
	    "WPSS ring preserved and recorded: %u %#x", doorbell.other, doorbell.first_other);
	CHECK(pending_count == 1 && pending[0] == (24u << 16 | 0),
	    "only WPSS ring left pending: count=%u head=%#x", pending_count, pending[0]);
}

static void
ipa_item_follows_fw(void)
{
	phone();
	boot_args = "";
	CHECK(ipa_fw_enabled() == 1 && ipa_item_wanted() == 497, "default keeps item 497: fw=%u item=%u",
	    ipa_fw_enabled(), ipa_item_wanted());
	boot_args = "modem_ipa_fw=0";
	CHECK(ipa_fw_enabled() == 0 && ipa_item_wanted() == 0, "modem_ipa_fw=0 skips phantom item 497: fw=%u item=%u",
	    ipa_fw_enabled(), ipa_item_wanted());
	boot_args = "modem_ipa_fw=0 modem_ipa_item=497";
	CHECK(ipa_item_wanted() == 497, "explicit modem_ipa_item=497 overrides modem_ipa_fw=0: %u", ipa_item_wanted());
	boot_args = "modem_ipa_fw=1 modem_ipa_item=0";
	CHECK(ipa_item_wanted() == 0, "explicit modem_ipa_item=0 overrides modem_ipa_fw=1: %u", ipa_item_wanted());
}

static void
rmtfs_nav_policy(void)
{
	struct hakios_board garnet = { .soc = "sm7435" };
	struct hakios_board redwood = { .soc = "sm7325" };

	phone();
	test_board = NULL;
	boot_args = "";
	CHECK(rmtfs_dest_count() == 3, "NULL board keeps 3 dests (with NAV): %u", rmtfs_dest_count());
	test_board = &redwood;
	CHECK(rmtfs_dest_count() == 3, "sm7325 keeps 3 dests (with NAV): %u", rmtfs_dest_count());
	boot_args = "modem_no_nav=1";
	CHECK(rmtfs_dest_count() == 2, "modem_no_nav=1 drops NAV on sm7325: %u", rmtfs_dest_count());
	boot_args = "";
	test_board = &garnet;
	CHECK(rmtfs_dest_count() == 2, "sm7435 defaults to 2 dests (no NAV in live DT): %u", rmtfs_dest_count());
	test_board = NULL;
}

static void
diag_q6ss_guard(void)
{
	struct hakios_board garnet = { .soc = "sm7435" };
	struct hakios_board redwood = { .soc = "sm7325" };

	phone();
	ipa_version = 0;
	test_board = &garnet;
	q6ss_maps = rpmh_stats_maps = 0;
	boot_args = "";
	diag_mmio_opt_in("9");
	CHECK(rpmh_stats_maps == 0 && q6ss_maps == 0, "default modem_diag_mmio=0 maps nothing: %u/%u",
	    rpmh_stats_maps, q6ss_maps);
	boot_args = "modem_diag_mmio=1";
	diag_mmio_opt_in("9");
	CHECK(rpmh_stats_maps == 1 && q6ss_maps == 0, "modem_diag_mmio=1 maps rpmh-stats only: %u/%u",
	    rpmh_stats_maps, q6ss_maps);
	boot_args = "modem_diag_mmio=2";
	diag_mmio_opt_in("9");
	CHECK(rpmh_stats_maps == 2 && q6ss_maps == 0, "modem_diag_mmio=2 skips q6ss on sm7435: %u/%u",
	    rpmh_stats_maps, q6ss_maps);
	test_board = &redwood;
	ipa_version = 52;
	diag_mmio_opt_in("9");
	CHECK(rpmh_stats_maps == 3 && q6ss_maps == 0, "modem_diag_mmio=2 skips q6ss when ipa_version>=50: %u/%u",
	    rpmh_stats_maps, q6ss_maps);
	ipa_version = 0;
	diag_mmio_opt_in("9");
	CHECK(rpmh_stats_maps == 4 && q6ss_maps == 1, "modem_diag_mmio=2 allows q6ss on sm7325 v4: %u/%u",
	    rpmh_stats_maps, q6ss_maps);
	test_board = NULL;
}

static void
rproc_bw_preserves_ddr(void)
{
	phone();
	boot_args = "ddr=2 cpufreq=1";
	CHECK(ddr_vote_active(), "ddr=2 cpufreq=1 marks shared DDR vote active");
	CHECK(!rproc_bw_vote(true), "rproc_bw_vote(true) preserves active ddr=2 without touching RSC");
	CHECK(!rproc_bw_vote(false), "rproc_bw_vote(false) preserves active ddr=2 without wiping RSC");
	boot_args = "ddr=0 cpufreq=1";
	CHECK(!ddr_vote_active(), "ddr=0 disables shared DDR guard");
	boot_args = "ddr=2 cpufreq=0";
	CHECK(!ddr_vote_active(), "cpufreq=0 disables shared DDR guard");
	boot_args = "ddr=2 cpufreq=1 ddr_vote=0";
	CHECK(!ddr_vote_active(), "ddr_vote=0 disables shared DDR guard");
	CHECK(bcm_vote_word("ACV", true) == BCM_VOTE(1, BCM_ACV_APPS),
	    "ACV on uses BCM_ACV_APPS (8): %#x", bcm_vote_word("ACV", true));
	CHECK(bcm_vote_word("ACV", false) == BCM_VOTE(0, 0),
	    "ACV off clears cleanly: %#x", bcm_vote_word("ACV", false));
	CHECK(bcm_vote_word("MC0", true) == BCM_VOTE(1, 0x3fffu),
	    "MC0 on keeps max vote: %#x", bcm_vote_word("MC0", true));
	CHECK(bcm_vote_word("SH0", false) == BCM_VOTE(0, 0),
	    "SH0 off clears cleanly: %#x", bcm_vote_word("SH0", false));
}

static void
postmortem_scan(void)
{
	static uint8_t buf[0x4000];
	unsigned shown, before_unmaps;
	const char *s1 = "MODEM_ASSERT fail at foo.c:42";
	const char *s2 = "MODEM_ASSERT fail at foo.c:42";
	const char *s3 = "GLINK version mismatch!";
	const uint32_t magic[4] = { 0xdeadbeefu, 0x11223344u, 0x55667788u, 0x99aabbccu };

	memset(buf, 0, sizeof(buf));
	mpss_memory_size = sizeof(buf);
	pm_segs = 3;
	pm_size = sizeof(buf);
	/* seg 0: clean zeroed BSS */
	pm_seg[0].at = 0x0000; pm_seg[0].file_size = 0x0100; pm_seg[0].memory_size = 0x1000;
	/* seg 1: duplicate error string + unique GLINK string past filesz */
	pm_seg[1].at = 0x1000; pm_seg[1].file_size = 0x0100; pm_seg[1].memory_size = 0x2000;
	memcpy(buf + 0x1200, s1, strlen(s1) + 1);
	memcpy(buf + 0x1300, s2, strlen(s2) + 1);
	memcpy(buf + 0x1400, s3, strlen(s3) + 1);
	/* seg 2: binary-only nonzero words + out-of-bounds segment guard check */
	pm_seg[2].at = 0x3000; pm_seg[2].file_size = 0x0000; pm_seg[2].memory_size = 0x1000;
	memcpy(buf + 0x3080, magic, sizeof(magic));

	CHECK(pm_contains("foo bar ASSERT baz", "ASSERT"), "pm_contains finds substring");
	CHECK(!pm_contains("clean boot ok", "ASSERT"), "pm_contains rejects missing substring");

	pm_mock_buf = buf;
	pm_mock_size = sizeof(buf);
	before_unmaps = io_unmaps;
	shown = modem_postmortem_scan(buf, 0x8bc00000ull, sizeof(buf));
	CHECK(shown == 2, "dedupes identical string and finds 2 unique telling strings: %u", shown);
	modem_postmortem(0x8bc00000ull);
	CHECK(io_unmaps == before_unmaps + 1, "modem_postmortem unmaps region cleanly: %u", io_unmaps - before_unmaps);
	/* Out-of-bounds pm_size must refuse to map */
	pm_size = sizeof(buf) + 0x1000u;
	modem_postmortem(0x8bc00000ull);
	CHECK(io_unmaps == before_unmaps + 1, "modem_postmortem refuses oversized pm_size");
	pm_mock_buf = NULL;
}

static void
android_trace_alignment(void)
{
	struct hakios_board garnet = { .soc = "sm7435" };
	struct hakios_board redwood = { .soc = "sm7325" };
	struct smp2p ours, theirs;

	phone();
	test_board = &garnet;
	boot_args = "";
	CHECK(mpss_mss_level(384) == 56, "sm7435 defaults mss.lvl to 56 (index 1): %u", mpss_mss_level(384));
	CHECK(mpss_mss_level(0) == 0, "mss.lvl release stays 0: %u", mpss_mss_level(0));
	boot_args = "modem_mss_lvl=320";
	CHECK(mpss_mss_level(384) == 320, "modem_mss_lvl overrides sm7435 default: %u", mpss_mss_level(384));
	boot_args = "";
	test_board = &redwood;
	CHECK(mpss_mss_level(384) == 384, "sm7325 keeps requested mss.lvl 384: %u", mpss_mss_level(384));
	test_board = NULL;

	mpss_memory_size = 0xe600000u;
	image.size = 0xd700000u;
	boot_args = "";
	CHECK(mpss_mem_setup_size() == 0xd700000u, "SCM_PAS_MEM_SETUP defaults to image.size: %#x", mpss_mem_setup_size());
	boot_args = "modem_full_mem=1";
	CHECK(mpss_mem_setup_size() == 0xe600000u, "modem_full_mem=1 restores full region: %#x", mpss_mem_setup_size());
	boot_args = "";
	image.size = 0;
	CHECK(mpss_mem_setup_size() == 0xe600000u, "zero image.size falls back to full region: %#x", mpss_mem_setup_size());
	image.size = 0xf000000u;
	CHECK(mpss_mem_setup_size() == 0xe600000u, "oversized image.size clamps to full region: %#x", mpss_mem_setup_size());

	/* SMP2P negotiation must ring IPCC_SMP2P immediately (matches Linux qcom_smp2p_negotiate()) */
	shared_memory();
	smem = smem_bytes;
	memset(&ours, 0, sizeof(ours));
	memset(&theirs, 0, sizeof(theirs));
	ours.magic = theirs.magic = SMP2P_MAGIC;
	ours.version = (SMP2P_RESTART_ACKS << 8) | SMP2P_VERSION;
	theirs.version = (SMP2P_RESTART_ACKS << 8) | SMP2P_VERSION;
	our_item = 0x1000u;
	memcpy(smem_bytes + our_item, &ours, sizeof(ours));
	ipcc.base = IPCC_AT;
	ipcc_sent_count = 0;
	smp2p_agreed = false;
	smp2p_restart_acks = 0;
	smp2p_restart_acked = false;
	dsp_listen(&theirs);
	CHECK(smp2p_agreed, "dsp_listen agrees on SMP2P version/features");
	CHECK(ipcc_sent_count == 1 && ipcc_sent[0] == (IPCC_MPSS << 16 | IPCC_SMP2P),
	    "dsp_listen rings IPCC_SMP2P on agreement: count=%u val=%#x", ipcc_sent_count, ipcc_sent[0]);
	dsp_listen(&theirs);
	CHECK(ipcc_sent_count == 1, "dsp_listen does not re-ring after already agreed: count=%u", ipcc_sent_count);
}

/* Read the next GLINK_DATA message payload (stripping the 20-byte QRTR header) from our outgoing queue. */
static size_t
modem_reads_qrtr(uint8_t *out, size_t max_out)
{
	uint32_t head;
	size_t got = 0;

	lck_mtx_lock(&glink_lock);
	head = smem_u32(descriptor_at + GLINK_OUR_HEAD);
	while (ours_read != head) {
		struct glink_message message;
		uint32_t words[2] = { 0, 0 }, length = sizeof(message);

		for (uint32_t i = 0; i < sizeof(message); i++) {
			((uint8_t *)&message)[i] = smem_bytes[ours_at + (ours_read + i) % QUEUE_BYTES];
		}
		if (message.command == GLINK_DATA) {
			for (uint32_t i = 0; i < sizeof(words); i++) {
				((uint8_t *)words)[i] = smem_bytes[ours_at + (ours_read + 8 + i) % QUEUE_BYTES];
			}
			length = 16 + words[0];
			if (got == 0 && words[0] > sizeof(struct qrtr_header)) {
				struct qrtr_header hdr;
				uint32_t payload;

				for (uint32_t i = 0; i < sizeof(hdr); i++) {
					((uint8_t *)&hdr)[i] = smem_bytes[ours_at + (ours_read + 16 + i) % QUEUE_BYTES];
				}
				payload = hdr.size;
				if (payload <= max_out && sizeof(hdr) + payload <= words[0]) {
					for (uint32_t i = 0; i < payload; i++) {
						out[i] = smem_bytes[ours_at + (ours_read + 16 + sizeof(hdr) + i) % QUEUE_BYTES];
					}
					got = payload;
				}
			}
		} else if (message.command == GLINK_OPEN) {
			length += message.param2;
		} else if (message.command == GLINK_INTENT) {
			length += 8 * message.param2;
		}
		ours_read = (ours_read + ((length + 7) & ~7u)) % QUEUE_BYTES;
		if (got != 0) {
			break;
		}
	}
	smem_set_u32(descriptor_at + GLINK_OUR_TAIL, ours_read);
	lck_mtx_unlock(&glink_lock);
	return got;
}

static void
ipa_v52_init_driver_tlvs(void)
{
	struct hakios_qrtr_port port;
	uint32_t intent[2] = { 0x800, 11 };
	uint8_t p[512];
	size_t n;
	uint16_t len, pos;
	bool found_21 = false, found_22 = false, found_23 = false, found_24 = false, found_25 = false;

	phone();
	shared_memory();
	glink_queues();
	link_taken_up();
	channel_opened(4);
	modem_says(GLINK_INTENT, 4, 1, intent, sizeof(intent));
	pump();
	memset(&port, 0, sizeof(port));
	port.number = 9;
	ipa_client_port = &port;
	ipa_modem_node = 0;
	ipa_modem_port = 32;
	ipa_version = 52;
	ipa_mem_offset = 0;
	ipa_smem_size = 0xb000u;
	boot_args = "modem_ipa_no_probe=1";
	ipa_init_driver();
	n = modem_reads_qrtr(p, sizeof(p));
	CHECK(n > 7, "ipa_init_driver sends 1 QRTR packet: %zu bytes", n);
	CHECK(modem_reads_qrtr(p + 256, 256) == 0, "no extra packet when modem_ipa_no_probe=1");
	len = (uint16_t)(p[5] | (p[6] << 8));
	CHECK(n == (size_t)(7 + len), "QMI length matches packet length: %zu vs %u", n, 7 + len);
	CHECK(p[3] == IPA_QMI_INIT_DRIVER, "message is INIT_DRIVER (0x21)");
	for (pos = 7; pos + 3 <= n;) {
		uint8_t t = p[pos];
		uint16_t tl = (uint16_t)(p[pos + 1] | (p[pos + 2] << 8));
		const uint8_t *v = p + pos + 3;

		if (t == 0x21) {
			uint32_t s = (uint32_t)(v[0] | v[1] << 8 | v[2] << 16 | v[3] << 24);

			CHECK(tl == 4 && s == 0u, "TLV 0x21 drop_stats offset is 0 on IPA v5.2 (hak22): %#x", s);
			found_21 = true;
		} else if (t == 0x22) {
			uint32_t s = (uint32_t)(v[0] | v[1] << 8 | v[2] << 16 | v[3] << 24);

			CHECK(tl == 4 && s == 0u, "TLV 0x22 drop_stats size is 0 on IPA v5.2 (hak22): %#x", s);
			found_22 = true;
		} else if (t == 0x23) {
			uint32_t s = (uint32_t)(v[0] | v[1] << 8 | v[2] << 16 | v[3] << 24);
			uint32_t sz = (uint32_t)(v[4] | v[5] << 8 | v[6] << 16 | v[7] << 24);

			CHECK(tl == 10 && s == 0x1cd0u && sz == 0x0340u && v[8] == 128 && v[9] == 179,
			    "TLV 0x23 fnr_stats matches live Garnet ipc_ipa.log: tl=%u %#x/%#x %u..%u", tl, s, sz, v[8], v[9]);
			found_23 = true;
		} else if (t == 0x24) {
			uint32_t s = (uint32_t)(v[0] | v[1] << 8 | v[2] << 16 | v[3] << 24);
			uint32_t sz = (uint32_t)(v[4] | v[5] << 8 | v[6] << 16 | v[7] << 24);

			CHECK(tl == 8 && s == 0 && sz == 0xb000u,
			    "TLV 0x24 smem_info matches DT 0xb000: tl=%u %#x/%#x", tl, s, sz);
			found_24 = true;
		} else if (t == 0x25) {
			uint32_t s = (uint32_t)(v[0] | v[1] << 8 | v[2] << 16 | v[3] << 24);
			uint32_t sz = (uint32_t)(v[4] | v[5] << 8 | v[6] << 16 | v[7] << 24);
			uint32_t i497_sz = 0, i497_off = smem_item(497, &i497_sz);
			uint32_t want_addr = (i497_off != 0 && i497_sz >= 0x800u) ? (smem_phys + i497_off) : 0u;
			uint32_t want_sz = want_addr != 0 ? 0x800u : 0u;

			CHECK(tl == 8 && s == want_addr && sz == want_sz,
			    "TLV 0x25 matches live Garnet wire trace (item497 phys, 0x800): tl=%u %#x/%#x (want %#x/%#x)",
			    tl, s, sz, want_addr, want_sz);
			found_25 = true;
		}
		pos = (uint16_t)(pos + 3 + tl);
	}
	CHECK(found_21 && found_22 && found_23 && found_24 && found_25, "TLV 0x21/0x22/0x23/0x24/0x25 match live Garnet IPA v5.2");

	/* Opt-out flag modem_ipa_no_ext_tlv=1 omits 0x23/0x24/0x25 */
	intent[1] = 12;
	modem_says(GLINK_INTENT, 4, 1, intent, sizeof(intent));
	pump();
	boot_args = "modem_ipa_no_probe=1 modem_ipa_no_ext_tlv=1";
	found_23 = found_24 = found_25 = false;
	ipa_init_driver();
	n = modem_reads_qrtr(p, sizeof(p));
	CHECK(n > 7, "opt-out ipa_init_driver sends 1 QRTR packet: %zu bytes", n);
	for (pos = 7; pos + 3 <= n;) {
		uint8_t t = p[pos];
		uint16_t tl = (uint16_t)(p[pos + 1] | (p[pos + 2] << 8));

		if (t == 0x23) found_23 = true;
		if (t == 0x24) found_24 = true;
		if (t == 0x25) found_25 = true;
		pos = (uint16_t)(pos + 3 + tl);
	}
	CHECK(!found_23 && !found_24 && !found_25, "modem_ipa_no_ext_tlv=1 suppresses TLV 0x23/0x24/0x25");
	boot_args = "";
	ipa_version = 0;
	ipa_client_port = NULL;
}

static uint8_t *fake_fat_img;
static size_t fake_fat_len;
static unsigned fake_fat_reads;

static int
fake_fat_ufs_read(const char *name, uint64_t offset, uint8_t *to, uint64_t size, uint64_t *whole)
{
	if (strcmp(name, "modem") != 0 || fake_fat_img == NULL) {
		return ENOENT;
	}
	if (whole != NULL) {
		*whole = fake_fat_len;
	}
	if (size == 0) {
		return 0;
	}
	if (offset > fake_fat_len || size > fake_fat_len - offset) {
		return EINVAL;
	}
	memcpy(to, fake_fat_img + offset, (size_t)size);
	fake_fat_reads++;
	return 0;
}

static void
put_le16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xff);
	p[1] = (uint8_t)(v >> 8);
}

static void
put_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xff);
	p[1] = (uint8_t)((v >> 8) & 0xff);
	p[2] = (uint8_t)((v >> 16) & 0xff);
	p[3] = (uint8_t)(v >> 24);
}

static uint8_t
put_fat_lfn_and_sfn(uint8_t *dir, unsigned slot, const char *lfn, const char sfn11[11], uint8_t attr, uint16_t clus, uint32_t fsize)
{
	static const uint8_t lfn_offs[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
	uint8_t sum = mf16_sfn_sum((const uint8_t *)sfn11);
	size_t n = strlen(lfn);
	unsigned chunks = (unsigned)((n + 12) / 13);

	for (unsigned c = chunks; c >= 1; c--) {
		uint8_t *e = dir + (slot++) * 32u;
		memset(e, 0xff, 32);
		e[0] = (uint8_t)(c | (c == chunks ? 0x40u : 0u));
		e[11] = 0x0f;
		e[12] = 0;
		e[13] = sum;
		e[26] = 0;
		e[27] = 0;
		for (unsigned k = 0; k < 13; k++) {
			size_t idx = (size_t)(c - 1) * 13u + k;
			uint16_t ch = idx < n ? (uint8_t)lfn[idx] : (idx == n ? 0x0000 : 0xffff);
			put_le16(e + lfn_offs[k], ch);
		}
	}
	uint8_t *s = dir + (slot++) * 32u;
	memset(s, 0, 32);
	memcpy(s, sfn11, 11);
	s[11] = attr;
	put_le16(s + 26, clus);
	put_le32(s + 28, fsize);
	return (uint8_t)slot;
}

static void
fat16_tftp_read(void)
{
	/* Match Garnet modem_a geometry: 4 KiB sectors, 4 sectors/cluster (16 KiB), 512 root entries, 12 FAT sectors */
	const uint32_t bps = 4096, spc = 4, csz = bps * spc, rsvd = 1, nfats = 2, rde = 512, spf = 12;
	const uint32_t fat_off = rsvd * bps;
	const uint32_t root_off = fat_off + nfats * spf * bps;
	const uint32_t root_bytes = rde * 32u;
	const uint32_t data_off = root_off + root_bytes;
	/* Cluster count must be >= 4085 for FAT16; sparse-fill only metadata + test clusters */
	const uint32_t tot_secs = (data_off / bps) + 4100u * spc;
	const size_t img_len = (size_t)data_off + 8u * csz;
	uint8_t *img = calloc(1, img_len);
	uint8_t *fat, *root, *d;
	uint64_t got_sz = 0;
	const uint8_t *got;
	uint8_t expect[20000];
	unsigned slot;

	CHECK(img != NULL, "alloc fake FAT16 image");
	/* BPB */
	put_le16(img + 11, bps);
	img[13] = spc;
	put_le16(img + 14, rsvd);
	img[16] = nfats;
	put_le16(img + 17, rde);
	put_le16(img + 22, spf);
	put_le32(img + 32, tot_secs);
	memcpy(img + 54, "FAT16   ", 8);
	img[510] = 0x55;
	img[511] = 0xaa;

	fat = img + fat_off;
	root = img + root_off;
	/* Cluster 2 = image/, 3 = modem_pr/, 4 = so/, 5 -> 7 = fragmented 20000 B file, 6 = cycle loop dir */
	put_le16(fat + 2 * 2, 0xffff);
	put_le16(fat + 3 * 2, 0xffff);
	put_le16(fat + 4 * 2, 0xffff);
	put_le16(fat + 5 * 2, 7);
	put_le16(fat + 7 * 2, 0xffff);
	put_le16(fat + 6 * 2, 6); /* self-cycle */

	/* Root: image/ and loop/ */
	slot = put_fat_lfn_and_sfn(root, 0, "image", "IMAGE      ", 0x10, 2, 0);
	(void)put_fat_lfn_and_sfn(root, slot, "loop", "LOOP       ", 0x10, 6, 0);
	/* image/: modem_pr/ */
	d = img + data_off + (2u - 2u) * csz;
	slot = put_fat_lfn_and_sfn(d, 0, "modem_pr", "MODEM_PR   ", 0x10, 3, 0);
	/* image/modem.mdt, the phone's own modem image (cluster 8) */
	put_le16(fat + 8 * 2, 0xffff);
	(void)put_fat_lfn_and_sfn(d, slot, "modem.mdt", "MODEM   MDT", 0x20, 8, 100);
	memset(img + data_off + (8u - 2u) * csz, 0x5a, 100);
	/* modem_pr/: so/ */
	d = img + data_off + (3u - 2u) * csz;
	(void)put_fat_lfn_and_sfn(d, 0, "so", "SO         ", 0x10, 4, 0);
	/* so/: 911_0_0_longname.mbn (fragmented across clusters 5 and 7) */
	d = img + data_off + (4u - 2u) * csz;
	(void)put_fat_lfn_and_sfn(d, 0, "911_0_0_longname.mbn", "911_0_~1MBN", 0x20, 5, sizeof(expect));
	for (size_t i = 0; i < sizeof(expect); i++) {
		expect[i] = (uint8_t)((i * 37u + 13u) & 0xff);
	}
	memcpy(img + data_off + (5u - 2u) * csz, expect, csz);
	memcpy(img + data_off + (7u - 2u) * csz, expect + csz, sizeof(expect) - csz);

	fake_fat_img = img;
	fake_fat_len = img_len;
	fake_fat_reads = 0;
	test_ufs_read_hook = fake_fat_ufs_read;
	boot_args = "";
	mpss_fat16_fini();

	got = mpss_fat16_read_file("IMAGE/Modem_Pr/so/911_0_0_longname.mbn", &got_sz);
	CHECK(got != NULL && got_sz == sizeof(expect), "LFN fragmented 4K-sector FAT16 read");
	if (got != NULL && got_sz == sizeof(expect)) {
		CHECK(memcmp(got, expect, sizeof(expect)) == 0, "FAT16 bytes match across cluster jump 5->7");
	}
	if (got != NULL) {
		free(__DECONST(void *, got));
	}
	CHECK(mpss_fat16_read_file("image/modem_pr/so/missing.mbn", &got_sz) == NULL, "missing file returns NULL");
	CHECK(mpss_fat16_read_file("image/../image/modem_pr/so/911_0_0_longname.mbn", &got_sz) == NULL, "dotdot traversal rejected");
	CHECK(mpss_fat16_read_file("loop/anything.bin", &got_sz) == NULL, "directory cycle rejected cleanly");

	{
		uint64_t ours = 0;
		const uint8_t *mdt;

		image_from_partition = true;
		mdt = image_file("modem.mdt", &got_sz, &ours);
		CHECK(mdt != NULL && got_sz == 100 && ours == 100 && mdt[0] == 0x5a && mdt[99] == 0x5a,
		    "the modem image comes from the phone's own partition");
		free(__DECONST(void *, mdt));
		CHECK(image_file("modem.b00", &got_sz, &ours) == NULL && ours == 0, "a missing segment is not filled from elsewhere");
		image_from_partition = false;
		CHECK(image_file("modem.mdt", &got_sz, &ours) == NULL, "the staged source does not read the partition");
	}
	CHECK(MPSS_FAT16_MAX_FILE_BYTES >= (41u << 20), "the largest modem segment fits the FAT16 reader");

	/* Opt-out check */
	mpss_fat16_fini();
	boot_args = "modem_no_fat16=1";
	CHECK(mpss_fat16_read_file("image/modem_pr/so/911_0_0_longname.mbn", &got_sz) == NULL, "modem_no_fat16=1 disables FAT16");

	mpss_fat16_fini();
	boot_args = "";
	test_ufs_read_hook = NULL;
	fake_fat_img = NULL;
	fake_fat_len = 0;
	free(img);
}

static void
dms_error60_lpm_fallback(void)
{
	CHECK(dms_should_try_lpm(52), "error 52 triggers LOW POWER -> ONLINE");
	CHECK(dms_should_try_lpm(60), "error 60 triggers LOW POWER -> ONLINE");
	CHECK(!dms_should_try_lpm(0), "error 0 does not trigger LPM fallback");
	CHECK(!dms_should_try_lpm(1), "error 1 does not trigger LPM fallback");
	CHECK(strcmp(dms_error_name(52), "DeviceNotReady") == 0, "error 52 name");
	CHECK(strcmp(dms_error_name(60), "InvalidTransition") == 0, "error 60 name");
	CHECK(strcmp(dms_error_name(37), "UimUninitialized") == 0, "error 37 name");
	CHECK(sizeof(tftp_transfers[0].name) >= 192, "tftp name buffer holds long mcfg_sw paths");
	CHECK(sizeof(tftp_files[0].name) >= 192, "tftp_files name buffer holds long mcfg_sw paths");
}

static void
wds_garnet_b0_sequence(void)
{
	struct hakios_qrtr_port port;
	uint32_t intent[2] = { 0x800, 30 };
	uint8_t p[256];
	uint8_t rsp_ok[14] = { 2, 0, 0, 0, 0, 7, 0, 2, 4, 0, 0, 0, 0, 0 };
	uint8_t rsp_b0[18] = { 2, 0, 0, 0xb0, 0x00, 11, 0, 2, 4, 0, 0, 0, 0, 0, 0x10, 1, 0, 0xff };
	size_t n;

	phone();
	shared_memory();
	glink_queues();
	link_taken_up();
	channel_opened(4);
	for (unsigned i = 0; i < 8; i++) {
		intent[1] = 30 + i;
		modem_says(GLINK_INTENT, 4, 1, intent, sizeof(intent));
	}
	pump();

	memset(&port, 0, sizeof(port));
	port.number = 12;
	wds_port = &port;
	wds_node = 0;
	wds_port_number = 85;
	ipa_version = 52;
	dpm_done = true;
	wda_done = true;
	modem_dead = false;
	wds_up = false;
	wds_registered = false;
	wds_bind_sent = wds_bind_sub_done = wds_ip_family_done = wds_event_report_sent = wds_b0_done = false;
	wds_bind_sub_phase = 0;
	wds_bound = wds_start_pending = false;
	boot_args = "modem_data_mux=3";

	CHECK(sizeof(qrtr_ports) / sizeof(qrtr_ports[0]) == 64, "qrtr_ports cap raised to 64");
	CHECK(sizeof(qrtr_servers) / sizeof(qrtr_servers[0]) == 128, "qrtr_servers cap raised to 128");
	CHECK(hakios_cell_mux() == 3, "hakios_cell_mux() honors modem_data_mux=3");

	/* Step 1: BIND_MUX_DATA_PORT (0x00a2) with mux 3 */
	wds_advance();
	n = modem_reads_qrtr(p, sizeof(p));
	CHECK(n == 22 && (p[3] | p[4] << 8) == WDS_BIND_MUX_DATA_PORT && p[n - 1] == 3,
	    "step 1: 0x00a2 binds mux 3 (n=%zu msg=%#x mux=%u)", n, n >= 5 ? (p[3] | p[4] << 8) : 0, n ? p[n - 1] : 0);

	/* Step 2: 0x00a2 RSP -> 0x00af #1 */
	rsp_ok[3] = 0xa2; rsp_ok[4] = 0;
	wds_receive(NULL, 0, 85, rsp_ok, sizeof(rsp_ok));
	n = modem_reads_qrtr(p, sizeof(p));
	CHECK(n == 14 && (p[3] | p[4] << 8) == WDS_BIND_SUBSCRIPTION && wds_bind_sub_phase == 0,
	    "step 2: 0x00af #1 sent (n=%zu msg=%#x)", n, n >= 5 ? (p[3] | p[4] << 8) : 0);

	/* Step 3: 0x00af #1 RSP -> 0x004d (IPv4) */
	rsp_ok[3] = 0xaf; rsp_ok[4] = 0;
	wds_receive(NULL, 0, 85, rsp_ok, sizeof(rsp_ok));
	n = modem_reads_qrtr(p, sizeof(p));
	CHECK(n == 11 && (p[3] | p[4] << 8) == WDS_SET_IP_FAMILY && p[10] == 4,
	    "step 3: 0x004d sets IPv4 (n=%zu msg=%#x)", n, n >= 5 ? (p[3] | p[4] << 8) : 0);

	/* Step 4: 0x004d RSP -> empty 7-byte 0x00b0 */
	rsp_ok[3] = 0x4d; rsp_ok[4] = 0;
	wds_receive(NULL, 0, 85, rsp_ok, sizeof(rsp_ok));
	n = modem_reads_qrtr(p, sizeof(p));
	CHECK(n == 7 && (p[3] | p[4] << 8) == WDS_GET_DEFAULT_PROFILE_NUM && !wds_ip_family_done,
	    "step 4: empty 7-byte 0x00b0 sent (n=%zu msg=%#x)", n, n >= 5 ? (p[3] | p[4] << 8) : 0);

	/* Step 5: 0x00b0 RSP -> 0x00af #2 */
	wds_receive(NULL, 0, 85, rsp_b0, sizeof(rsp_b0));
	n = modem_reads_qrtr(p, sizeof(p));
	CHECK(n == 14 && (p[3] | p[4] << 8) == WDS_BIND_SUBSCRIPTION && wds_bind_sub_phase == 1 && wds_b0_done,
	    "step 5: 0x00af #2 sent after 0x00b0 (n=%zu msg=%#x)", n, n >= 5 ? (p[3] | p[4] << 8) : 0);

	/* Step 6: 0x00af #2 RSP -> ready for START, NO 0x0001 sent by default */
	rsp_ok[3] = 0xaf; rsp_ok[4] = 0;
	wds_receive(NULL, 0, 85, rsp_ok, sizeof(rsp_ok));
	n = modem_reads_qrtr(p, sizeof(p));
	CHECK(n == 0 && wds_ip_family_done && !wds_event_report_sent,
	    "step 6: ready with no 0x0001 by default (n=%zu done=%d ev=%d)", n, wds_ip_family_done, wds_event_report_sent);

	boot_args = "";
	ipa_version = 0;
	wds_port = NULL;
}

static void
wds6_dual_stack_ipv6(void)
{
	struct hakios_qrtr_port port6;
	uint32_t intent[2] = { 0x800, 40 };
	uint8_t p[256];
	uint8_t rsp_ok[14] = { 2, 0, 0, 0, 0, 7, 0, 2, 4, 0, 0, 0, 0, 0 };
	uint8_t rsp_b0[18] = { 2, 0, 0, 0xb0, 0x00, 11, 0, 2, 4, 0, 0, 0, 0, 0, 0x10, 1, 0, 0xff };
	uint8_t rsp_start[21] = { 2, 0, 0, 0x20, 0x00, 14, 0, 2, 4, 0, 0, 0, 0, 0, 0x01, 4, 0, 0x11, 0x22, 0x33, 0x44 };
	uint8_t addr6[16] = { 0x24, 0x09, 0x40, 0xf4, 0x10, 0x2b, 0x00, 0x01, 0, 0, 0, 0, 0, 0, 0, 0x01 };
	uint8_t gw6[16] = { 0x24, 0x09, 0x40, 0xf4, 0x10, 0x2b, 0x00, 0x01, 0, 0, 0, 0, 0, 0, 0, 0x02 };
	uint8_t dns1[16] = { 0x24, 0x05, 0x02, 0x00, 0x08, 0x00, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x01 };
	uint8_t dns2[16] = { 0x24, 0x05, 0x02, 0x00, 0x08, 0x00, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x02 };
	uint8_t settings[200];
	unsigned at = 7;
	size_t n;

	phone();
	shared_memory();
	glink_queues();
	link_taken_up();
	channel_opened(4);
	for (unsigned i = 0; i < 8; i++) {
		intent[1] = 40 + i;
		modem_says(GLINK_INTENT, 4, 1, intent, sizeof(intent));
	}
	pump();

	memset(&port6, 0, sizeof(port6));
	port6.number = 13;
	wds6_port = &port6;
	wds6_node = 0;
	wds6_port_number = 86;
	wds_port = NULL;
	wds_port_number = 0;
	ipa_version = 52;
	CHECK(hakios_cell_mux() == 3, "IPA v5.2 defaults hakios_cell_mux() to 3");
	ipa_version = 41;
	CHECK(hakios_cell_mux() == 1, "IPA v4.11 defaults hakios_cell_mux() to 1");
	ipa_version = 52;

	boot_args = "";
	CHECK(wds_want_v4() && wds_want_v6(), "IPA v5.2 defaults to concurrent dual-stack v4+v6");
	boot_args = "modem_ipv6_off=1";
	CHECK(wds_want_v4() && !wds_want_v6(), "modem_ipv6_off=1 disables wds6");
	boot_args = "modem_ip_family=6";
	CHECK(!wds_want_v4() && wds_want_v6(), "modem_ip_family=6 selects IPv6 only");
	boot_args = "";

	dpm_done = true;
	wda_done = true;
	modem_dead = false;
	wds6_up = false;
	wds_registered = true;
	wds_profiles_queried = true;
	apn_asked_at = 0;
	bzero(&apn_list, sizeof(apn_list));
	apn_list.count = 1;
	apn_list.profile[0].number = 1;
	strlcpy(apn_list.profile[0].apn, "jionet", sizeof(apn_list.profile[0].apn));
	apn_turn = 1;
	wds6_bind_sent = wds6_bind_sub_done = wds6_b0_done = wds6_ip_family_done = wds6_start_pending = false;
	wds6_bind_sub_phase = 0;
	wds6_last_try = 0;
	cell_v6_calls = 0;

	wds6_advance();
	n = modem_reads_qrtr(p, sizeof(p));
	CHECK(n == 22 && (p[3] | p[4] << 8) == WDS_BIND_MUX_DATA_PORT && p[n - 1] == 3, "wds6 step 1: 0x00a2 mux 3");

	rsp_ok[3] = 0xa2; rsp_ok[4] = 0;
	wds6_receive(NULL, 0, 86, rsp_ok, sizeof(rsp_ok));
	n = modem_reads_qrtr(p, sizeof(p));
	CHECK(n == 14 && (p[3] | p[4] << 8) == WDS_BIND_SUBSCRIPTION, "wds6 step 2: 0x00af #1");

	rsp_ok[3] = 0xaf; rsp_ok[4] = 0;
	wds6_receive(NULL, 0, 86, rsp_ok, sizeof(rsp_ok));
	n = modem_reads_qrtr(p, sizeof(p));
	CHECK(n == 11 && (p[3] | p[4] << 8) == WDS_SET_IP_FAMILY && p[10] == 6, "wds6 step 3: 0x004d IPv6 (6)");

	rsp_ok[3] = 0x4d; rsp_ok[4] = 0;
	wds6_receive(NULL, 0, 86, rsp_ok, sizeof(rsp_ok));
	n = modem_reads_qrtr(p, sizeof(p));
	CHECK(n == 7 && (p[3] | p[4] << 8) == WDS_GET_DEFAULT_PROFILE_NUM, "wds6 step 4: 0x00b0");

	wds6_receive(NULL, 0, 86, rsp_b0, sizeof(rsp_b0));
	n = modem_reads_qrtr(p, sizeof(p));
	CHECK(n == 14 && (p[3] | p[4] << 8) == WDS_BIND_SUBSCRIPTION && wds6_bind_sub_phase == 1, "wds6 step 5: 0x00af #2");

	rsp_ok[3] = 0xaf; rsp_ok[4] = 0;
	wds6_last_try = 0;
	wds6_receive(NULL, 0, 86, rsp_ok, sizeof(rsp_ok));
	n = modem_reads_qrtr(p, sizeof(p));
	CHECK(n == 36 && (p[3] | p[4] << 8) == WDS_START_NETWORK_INTERFACE && p[23] == 6,
	    "wds6 step 6: 0x0020 START IPv6 matches Android 36 B (n=%zu fam=%u)", n, n > 23 ? p[23] : 0);

	wds6_receive(NULL, 0, 86, rsp_start, sizeof(rsp_start));
	n = modem_reads_qrtr(p, sizeof(p));
	CHECK(n == 14 && (p[3] | p[4] << 8) == WDS_GET_CURRENT_SETTINGS && p[10] == 0x10 && p[11] == 0xa3 && p[12] == 0x40 && p[13] == 0x02,
	    "wds6 step 7: 0x002d requests mask 0x0240a310");

	settings[0] = 2; settings[1] = 1; settings[2] = 0; settings[3] = 0x2d; settings[4] = 0;
	settings[at++] = 2; settings[at++] = 4; settings[at++] = 0; settings[at++] = 0; settings[at++] = 0; settings[at++] = 0; settings[at++] = 0;
	settings[at++] = 0x25; settings[at++] = 17; settings[at++] = 0; memcpy(settings + at, addr6, 16); at += 16; settings[at++] = 64;
	settings[at++] = 0x26; settings[at++] = 17; settings[at++] = 0; memcpy(settings + at, gw6, 16); at += 16; settings[at++] = 64;
	settings[at++] = 0x27; settings[at++] = 16; settings[at++] = 0; memcpy(settings + at, dns1, 16); at += 16;
	settings[at++] = 0x28; settings[at++] = 16; settings[at++] = 0; memcpy(settings + at, dns2, 16); at += 16;
	settings[at++] = 0x29; settings[at++] = 4; settings[at++] = 0; settings[at++] = 0x78; settings[at++] = 0x05; settings[at++] = 0; settings[at++] = 0;
	settings[5] = (uint8_t)(at - 7); settings[6] = (uint8_t)((at - 7) >> 8);
	wds6_receive(NULL, 0, 86, settings, at);
	CHECK(wds6_up && cell_v6_calls == 1 && cell_v6_last_up && cell_v6_last_plen == 64 && cell_v6_last_mtu == 1400,
	    "wds6 settings parsed & passed to hakios_cell_session_v6");
	CHECK(memcmp(cell_v6_last_addr, addr6, 16) == 0 && memcmp(cell_v6_last_gw, gw6, 16) == 0 &&
	    memcmp(cell_v6_last_dns1, dns1, 16) == 0 && memcmp(cell_v6_last_dns2, dns2, 16) == 0,
	    "wds6 IPv6 addr/gw/dns1/dns2 match");

	ipa_version = 0;
	wds6_port = NULL;
}

/*
 * On Garnet (IPA v5.2), INSTALL_FILTER_RULE (0x23) arrives after INIT_COMPLETE (0x22) and
 * DRIVER_INIT_COMPLETE (0x35). Verify ipa_host_receive() calls ipa_init_complete() so both
 * ENDP_DESC_IND (0x3f) and INSTALL_FILTER_RULE_EX (0x37) are sent, and SSR resets the flag.
 */
static void
ipa_v52_filters_ex_after_0x23(void)
{
	static const uint8_t reg[7] = { QMI_REQUEST, 1, 0, IPA_QMI_INDICATION_REGISTER, 0, 0, 0 };
	static const uint8_t drv_done[7] = { QMI_REQUEST, 2, 0, IPA_QMI_DRIVER_INIT_COMPLETE, 0, 0, 0 };
	uint32_t intent[2] = { 0x800, 50 };
	uint8_t flt_req[7 + 4 + 173];

	phone();
	shared_memory();
	glink_queues();
	link_taken_up();
	channel_opened(4);
	for (unsigned i = 0; i < 12; i++) {
		intent[1] = 50 + i;
		modem_says(GLINK_INTENT, 4, 1, intent, sizeof(intent));
	}
	pump();
	boot_args = "";
	ipa_version = 52;
	ipa_mem_offset = 0;
	ipa_smem_size = 0x4400;
	CHECK(ipa_qmi_start(), "IPA QMI ports open");
	ipa_client_server(NULL, true, IPA_QMI_SERVICE, 1, 2, 0, 0x30);
	ipa_host_receive(NULL, 0, 0x31, reg, sizeof(reg));
	ipa_answer(ipa_transaction, true);
	ipa_host_receive(NULL, 0, 0x31, drv_done, sizeof(drv_done));
	CHECK(ipa_indication_sent && ipa_uc_ready && !ipa_filters_answered && !ipa_endp_desc_sent && !ipa_filters_ex_sent,
	    "0x3f and 0x37 wait for 0x23");

	memset(flt_req, 0, sizeof(flt_req));
	flt_req[0] = QMI_REQUEST;
	flt_req[1] = 3;
	flt_req[3] = IPA_QMI_INSTALL_FILTER_RULE;
	flt_req[5] = (uint8_t)(sizeof(flt_req) - 7);
	flt_req[6] = (uint8_t)((sizeof(flt_req) - 7) >> 8);
	flt_req[7] = 0x15;
	flt_req[8] = 174;
	flt_req[9] = 0;
	flt_req[10] = 1;
	flt_req[11 + 168] = 0x42;
	ipa_host_receive(NULL, 0, 0x31, flt_req, sizeof(flt_req));
	CHECK(ipa_filters_answered && ipa_endp_desc_sent && ipa_filters_ex_sent,
	    "0x23 triggers both ENDP_DESC_IND (0x3f) and INSTALL_FILTER_RULE_EX (0x37)");

	ipa_client_server(NULL, true, IPA_QMI_SERVICE, 1, 2, 0, 0x30);
	CHECK(!ipa_filters_ex_sent && !ipa_endp_desc_sent && !ipa_filters_answered,
	    "SSR/re-arrival resets 0x37/0x3f/0x23 flags");
	ipa_qmi_stop();
	ipa_version = 0;
}

static void
wda_v52_qmapv5_clamped(void)
{
	struct hakios_qrtr_port port;
	uint32_t intent[2] = { 0x800, 40 };
	uint8_t p[128];
	size_t n;
	uint16_t sz = 0;
	const uint8_t *v;
	uint32_t u32;

	phone();
	shared_memory();
	glink_queues();
	link_taken_up();
	channel_opened(4);
	for (unsigned i = 0; i < 8; i++) {
		intent[1] = 40 + i;
		modem_says(GLINK_INTENT, 4, 1, intent, sizeof(intent));
	}
	pump();
	memset(&port, 0, sizeof(port));
	port.number = 15;
	wda_port = &port;
	wda_node = 0;
	wda_port_number = 75;

	/* IPA v5.2 defaults to QMAPv5 (9) matching live Garnet Android wire trace (618.7550). */
	ipa_version = 52;
	boot_args = "";
	wda_sent = false;
	wda_send_format();
	n = modem_reads_qrtr(p, sizeof(p));
	CHECK(n > 7 && (p[3] | p[4] << 8) == WDA_SET_DATA_FORMAT, "WDA 0x20 sent on v5.2 default (n=%zu)", n);
	v = qmi_tlv(p, n, 0x12, &sz);
	CHECK(v && sz == 4 && (memcpy(&u32, v, 4), u32 == 9u), "v5.2 default UL agg == 9 (QMAPv5)");
	v = qmi_tlv(p, n, 0x13, &sz);
	CHECK(v && sz == 4 && (memcpy(&u32, v, 4), u32 == 9u), "v5.2 default DL agg == 9 (QMAPv5)");
	v = qmi_tlv(p, n, 0x15, &sz);
	CHECK(v && sz == 4 && (memcpy(&u32, v, 4), u32 == 0x3fu), "v5.2 DL max dgrams == 0x3f (Android)");
	v = qmi_tlv(p, n, 0x16, &sz);
	CHECK(v && sz == 4 && (memcpy(&u32, v, 4), u32 == 0xfd4cu), "v5.2 DL max size == 0xfd4c (Android)");
	v = qmi_tlv(p, n, 0x1b, &sz);
	CHECK(v && sz == 4 && (memcpy(&u32, v, 4), u32 == 0x20u), "v5.2 UL max dgrams == 0x20 (Android)");
	v = qmi_tlv(p, n, 0x1c, &sz);
	CHECK(v && sz == 4 && (memcpy(&u32, v, 4), u32 == 0x4000u), "v5.2 UL max size == 0x4000 (Android)");

	/* Override modem_wda_qmap=5 restores QMAPv1 (5) with 16 / 0x3800. */
	boot_args = "modem_wda_qmap=5";
	wda_sent = false;
	wda_send_format();
	n = modem_reads_qrtr(p, sizeof(p));
	v = qmi_tlv(p, n, 0x12, &sz);
	CHECK(v && sz == 4 && (memcpy(&u32, v, 4), u32 == 5u), "modem_wda_qmap=5 overrides UL agg to 5");
	v = qmi_tlv(p, n, 0x16, &sz);
	CHECK(v && sz == 4 && (memcpy(&u32, v, 4), u32 == 0x3800u), "modem_wda_qmap=5 DL max size == 0x3800");
	CHECK(qmi_tlv(p, n, 0x1b, &sz) == NULL, "modem_wda_qmap=5 omits QMAPv5 UL TLV 0x1b");

	/* IPA v4.11 defaults to QMAPv1 (5). */
	ipa_version = 41;
	boot_args = "";
	wda_sent = false;
	wda_send_format();
	n = modem_reads_qrtr(p, sizeof(p));
	v = qmi_tlv(p, n, 0x12, &sz);
	CHECK(v && sz == 4 && (memcpy(&u32, v, 4), u32 == 5u), "v4.11 default UL agg stays 5");

	/* Verify wda_receive() logs full TLVs beyond byte 64 without truncation. */
	{
		uint8_t rsp[7 + 7 + 7 + 7 + 7 + 7 + 7 + 7 + 7 + 7 + 7 + 7];
		unsigned at = 7;

		rsp[0] = 2; rsp[1] = 0x43; rsp[2] = 0; rsp[3] = 0x20; rsp[4] = 0;
		rsp[at++] = 2; rsp[at++] = 4; rsp[at++] = 0; memset(rsp + at, 0, 4); at += 4;
		at += qmi_put_u32(rsp + at, 0x11, 2);
		at += qmi_put_u32(rsp + at, 0x12, 9);
		at += qmi_put_u32(rsp + at, 0x13, 9);
		at += qmi_put_u32(rsp + at, 0x15, 32);
		at += qmi_put_u32(rsp + at, 0x16, 0x4000);
		at += qmi_put_u32(rsp + at, 0x17, 1);
		at += qmi_put_u32(rsp + at, 0x18, 2048);
		at += qmi_put_u32(rsp + at, 0x1b, 1);
		at += qmi_put_u32(rsp + at, 0x1c, 2048);
		rsp[5] = (uint8_t)(at - 7); rsp[6] = (uint8_t)((at - 7) >> 8);
		wda_receive(NULL, 0, 75, rsp, at);
		CHECK(strstr(log_text, "1c:4=0x800") != NULL, "wda_receive logs full TLVs including 0x1c beyond byte 64");
		CHECK(strstr(log_text, "ul 1/0x800 dl 32/0x4000") != NULL, "wda_receive maps 0x15/0x16 to DL and 0x17/0x18 to UL");
	}

	wda_port = NULL;
	wda_port_number = 0;
	wda_sent = wda_done = wda_set = false;
	ipa_version = 0;
	boot_args = "";
}

static void
dsd_v52_init_sequence(void)
{
	struct hakios_qrtr_port port;
	uint32_t intent[2] = { 0x800, 60 };
	uint8_t p[128];
	size_t n;
	uint16_t sz = 0;
	const uint8_t *v;
	uint32_t u32;

	phone();
	shared_memory();
	glink_queues();
	link_taken_up();
	channel_opened(4);
	for (unsigned i = 0; i < 6; i++) {
		intent[1] = 60 + i;
		modem_says(GLINK_INTENT, 4, 1, intent, sizeof(intent));
	}
	pump();
	memset(&port, 0, sizeof(port));
	port.number = 18;
	dsd_port = &port;
	dsd_node = 0;
	dsd_port_number = 93;
	dsd_sent = dsd_done = false;
	dsd_step = 0;
	dsd_send_init();

	/* Step 1: only BIND_SUBSCRIPTION (0x27) is sent until answered */
	n = modem_reads_qrtr(p, sizeof(p));
	CHECK(n == 14 && (p[3] | p[4] << 8) == DSD_BIND_SUBSCRIPTION, "DSD 0x27 sent (n=%zu)", n);
	v = qmi_tlv(p, n, 0x01, &sz);
	CHECK(v && sz == 4 && (memcpy(&u32, v, 4), u32 == 1u), "DSD 0x27 binds sub 1");
	CHECK(modem_reads_qrtr(p, sizeof(p)) == 0 && !dsd_done, "DSD waits for 0x27 answer before sending 0x34");

	/* Answer 0x27 -> sends 0x34 (12=4) */
	{
		uint8_t rsp[14] = { 2, p[1], p[2], DSD_BIND_SUBSCRIPTION & 0xff, DSD_BIND_SUBSCRIPTION >> 8, 7, 0,
			2, 4, 0, 0, 0, 0, 0 };
		dsd_receive(NULL, 0, 93, rsp, sizeof(rsp));
	}
	n = modem_reads_qrtr(p, sizeof(p));
	CHECK(n == 14 && (p[3] | p[4] << 8) == DSD_NOTIFY_DATA_SETTING, "DSD 0x34 (12=4) sent (n=%zu)", n);
	v = qmi_tlv(p, n, 0x12, &sz);
	CHECK(v && sz == 4 && (memcpy(&u32, v, 4), u32 == 4u), "DSD 0x34 TLV 0x12 == 4");
	CHECK(!dsd_done, "DSD not done until second 0x34 answered");

	/* Answer 0x34(12=4) -> sends 0x34 (10=1) */
	{
		uint8_t rsp[14] = { 2, p[1], p[2], DSD_NOTIFY_DATA_SETTING & 0xff, DSD_NOTIFY_DATA_SETTING >> 8, 7, 0,
			2, 4, 0, 0, 0, 0, 0 };
		dsd_receive(NULL, 0, 93, rsp, sizeof(rsp));
	}
	n = modem_reads_qrtr(p, sizeof(p));
	CHECK(n == 11 && (p[3] | p[4] << 8) == DSD_NOTIFY_DATA_SETTING, "DSD 0x34 (10=1) sent (n=%zu)", n);
	v = qmi_tlv(p, n, 0x10, &sz);
	CHECK(v && sz == 1 && v[0] == 1u, "DSD 0x34 TLV 0x10 == 1 (mobile data ON)");

	/* Answer 0x34(10=1) -> dsd_done becomes true */
	{
		uint8_t rsp[14] = { 2, p[1], p[2], DSD_NOTIFY_DATA_SETTING & 0xff, DSD_NOTIFY_DATA_SETTING >> 8, 7, 0,
			2, 4, 0, 0, 0, 0, 0 };
		dsd_receive(NULL, 0, 93, rsp, sizeof(rsp));
	}
	CHECK(dsd_done, "DSD marks dsd_done after 0x34(10=1) answer");

	dsd_port = NULL;
	dsd_sent = dsd_done = false;
	dsd_step = 0;
}

static void
wds6_reopen_on_abort_or_no_effect(void)
{
	uint8_t ab_rsp[14] = { 2, 1, 0, WDS_ABORT & 0xff, WDS_ABORT >> 8, 7, 0,
		2, 4, 0, 1, 0, 22, 0 };
	uint8_t ne_rsp[14] = { 2, 2, 0, WDS_START_NETWORK_INTERFACE & 0xff, WDS_START_NETWORK_INTERFACE >> 8, 7, 0,
		2, 4, 0, 1, 0, 26, 0 };

	phone();
	shared_memory();
	glink_queues();
	link_taken_up();
	wds6_close();
	wds6_timeout_count = 1;
	wds6_receive(NULL, 0, 50, ab_rsp, sizeof(ab_rsp));
	CHECK(wds6_reopen_count == 1 && wds6_port != NULL, "wds6 reopens fresh client on ABORT error 22 (reopen=%u)", wds6_reopen_count);

	wds6_receive(NULL, 0, 50, ne_rsp, sizeof(ne_rsp));
	CHECK(wds6_reopen_count == 1 && wds6_no_effect_count == 1, "first NO_EFFECT does not reopen yet");
	wds6_receive(NULL, 0, 50, ne_rsp, sizeof(ne_rsp));
	CHECK(wds6_reopen_count == 2 && wds6_no_effect_count == 0, "second NO_EFFECT reopens fresh wds6 client (reopen=%u)", wds6_reopen_count);

	wds6_close();
}

static void
ipa_v52_hw_init_regs(void)
{
	uint8_t regs[0x1000];
	unsigned old_ver = ipa_version;
	struct block old_regs = ipa_regs;

	memset(regs, 0, sizeof(regs));
	/* Seed reset-like values matching pre-27 Garnet log */
	*(uint32_t *)(regs + 0x2c) = 0x01d30068u;
	*(uint32_t *)(regs + 0x54) = 0x00000080u;
	*(uint32_t *)(regs + 0x58) = 0x98780000u;
	*(uint32_t *)(regs + 0x604) = 0xffffffffu;
	*(uint32_t *)(regs + 0x6a0) = 0xffffffffu;
	*(uint32_t *)(regs + 0x6a4) = 0xffffffffu;

	ipa_version = 52;
	ipa_mock_buf = regs;
	ipa_mock_size = sizeof(regs);
	ipa_regs.base = (vm_offset_t)regs;
	ipa_regs.size = sizeof(regs);
	ipa_hardware_init();
	ipa_mock_buf = NULL;
	ipa_mock_size = 0;

	CHECK(*(uint32_t *)(regs + 0x54) == 0x0000000du, "v5.2 QSB_MAX_WRITES (0x54) == 0x0000000d (got %#x)", *(uint32_t *)(regs + 0x54));
	CHECK(*(uint32_t *)(regs + 0x58) == 0x9800000du, "v5.2 QSB_MAX_READS (0x58) == 0x9800000d (got %#x)", *(uint32_t *)(regs + 0x58));
	CHECK(*(uint32_t *)(regs + 0x2c) == 0x005301e8u, "v5.2 COMP_CFG (0x2c) == 0x005301e8 (got %#x)", *(uint32_t *)(regs + 0x2c));
	CHECK(*(uint32_t *)(regs + 0x4a8) == 0x00000100u, "v5.2 IDLE_INDICATION_CFG (0x4a8) == 0x100");
	CHECK(*(uint32_t *)(regs + 0x4ac) == 0x00180e8eu, "v5.2 QTIME_TIMESTAMP_CFG (0x4ac) == 0x180e8e");
	CHECK(*(uint32_t *)(regs + 0x4b0) == 0x800000bfu, "v5.2 TIMERS_XO_CLK_DIV_CFG (0x4b0) == 0x800000bf");
	CHECK(*(uint32_t *)(regs + 0x4b4) == 0x00000b63u, "v5.2 TIMERS_PULSE_GRAN_CFG (0x4b4) == 0xb63");
	CHECK(*(uint32_t *)(regs + 0x600) == 0x03030303u, "v5.2 DST_RSRC_GRP_01(0) (0x600) == 0x03030303");
	CHECK(*(uint32_t *)(regs + 0x604) == 0x17170000u, "v5.2 DST_RSRC_GRP_23(0) (0x604) == 0x17170000 (got %#x)", *(uint32_t *)(regs + 0x604));
	CHECK(*(uint32_t *)(regs + 0x6a0) == 0x00000021u, "v5.2 RSRC_GRP_CFG (0x6a0) == 0x21 (got %#x)", *(uint32_t *)(regs + 0x6a0));
	CHECK(*(uint32_t *)(regs + 0x6a4) == 0x00000000u, "v5.2 RSRC_GRP_CFG_EXT (0x6a4) == 0 (got %#x)", *(uint32_t *)(regs + 0x6a4));
	CHECK(*(uint32_t *)(regs + 0x38) == 0x08000b0bu, "v5.2 ROUTE (0x38) == 0x08000b0b");

	ipa_version = old_ver;
	ipa_regs = old_regs;
}

static unsigned
modem_read_data_packets(uint8_t (*pkts)[512], uint32_t *lens, unsigned max_pkts)
{
	uint32_t head;
	unsigned got = 0;

	lck_mtx_lock(&glink_lock);
	head = smem_u32(descriptor_at + GLINK_OUR_HEAD);
	while (ours_read != head && got < max_pkts) {
		struct glink_message message;
		uint32_t words[2] = { 0, 0 }, length = sizeof(message);

		for (uint32_t i = 0; i < sizeof(message); i++) {
			((uint8_t *)&message)[i] = smem_bytes[ours_at + (ours_read + i) % QUEUE_BYTES];
		}
		if (message.command == GLINK_DATA) {
			for (uint32_t i = 0; i < sizeof(words); i++) {
				((uint8_t *)words)[i] = smem_bytes[ours_at + (ours_read + 8 + i) % QUEUE_BYTES];
			}
			uint32_t copy = words[0] < 512u ? words[0] : 512u;
			for (uint32_t i = 0; i < copy; i++) {
				pkts[got][i] = smem_bytes[ours_at + (ours_read + 16 + i) % QUEUE_BYTES];
			}
			lens[got] = copy;
			got++;
			length = 16 + words[0];
		} else if (message.command == GLINK_OPEN) {
			length += message.param2;
		} else if (message.command == GLINK_INTENT) {
			length += 8 * message.param2;
		}
		ours_read = (ours_read + ((length + 7u) & ~7u)) % QUEUE_BYTES;
	}
	smem_set_u32(descriptor_at + GLINK_OUR_TAIL, ours_read);
	lck_mtx_unlock(&glink_lock);
	return got;
}

static void
qrtr_cross_dsp_bridge(void)
{
	uint32_t intents[16];
	uint8_t pkts[16][512];
	uint32_t lens[16];
	unsigned got;
	thread_t thread;

	mock_adsp_bridge_reset();
	mock_adsp_has_servreg66 = true;
	phone();
	shared_memory();
	glink_queues();
	link_taken_up();
	link_wanted = link_runs = true;
	CHECK(kernel_thread_start(link_thread, NULL, &thread) == KERN_SUCCESS, "the link's thread");

	channel_opened(5);
	for (unsigned i = 0; i < 8; i++) {
		intents[i * 2] = 0x800;
		intents[i * 2 + 1] = 10 + i;
	}
	modem_says(GLINK_INTENT, 5, 8, intents, sizeof(intents));
	modem_hello(5);

	/* 1. MPSS HELLO (from node 0!) triggers ADSP replay and delivers ADSP 66:74 to MPSS */
	got = 0;
	for (unsigned waited = 0; got < 2 && waited < 2000; waited += 5) {
		usleep(5000);
		got += modem_read_data_packets(pkts + got, lens + got, 16 - got);
	}
	CHECK(mock_adsp_replay_calls == 1u && qrtr_hello_answered == 1u,
	    "ADSP replay called on MPSS HELLO even with qrtr_peer==0");
	{
		bool saw_adsp_66 = false;
		for (unsigned i = 0; i < got; i++) {
			struct qrtr_header h;
			struct qrtr_control c;
			if (lens[i] >= sizeof(h) + sizeof(c)) {
				memcpy(&h, pkts[i], sizeof(h));
				memcpy(&c, pkts[i] + sizeof(h), sizeof(c));
				if (h.type == QRTR_NEW_SERVER && c.words[0] == 66u &&
				    c.words[2] == HAKIOS_QRTR_NODE_ADSP && c.words[3] == 2u) {
					saw_adsp_66 = true;
				}
			}
		}
		CHECK(saw_adsp_66, "MPSS received bridged ADSP 66:74 NEW_SERVER after HELLO");
	}

	/* 2. MPSS announces 66:180 -> forwarded to ADSP */
	{
		struct {
			struct qrtr_header h;
			struct qrtr_control c;
		} msg = {
			{ 1, QRTR_NEW_SERVER, HAKIOS_QRTR_NODE_MPSS, QRTR_CONTROL, 0, sizeof(struct qrtr_control), QRTR_US, QRTR_CONTROL },
			{ QRTR_NEW_SERVER, { 66u, (180u << 8) | 1u, HAKIOS_QRTR_NODE_MPSS, 1u } }
		};
		modem_sends(GLINK_DATA, 5, 2, &msg, sizeof(msg), 0);
	}
	WAIT_FOR(mock_adsp_rx_count >= 1u, 1000);
	CHECK(mock_adsp_rx_count >= 1u && mock_adsp_rx[0].hdr.type == QRTR_NEW_SERVER &&
	    mock_adsp_rx[0].hdr.to_node == HAKIOS_QRTR_NODE_ADSP,
	    "MPSS NEW_SERVER 66:180 forwarded to ADSP");

	/* 3. MPSS sends QRTR_DATA to ADSP (node 5, port 2) with confirm=1 -> forwarded verbatim */
	{
		uint8_t raw[sizeof(struct qrtr_header) + 8] = { 0 };
		struct qrtr_header h = { 1, QRTR_DATA, HAKIOS_QRTR_NODE_MPSS, 0x120, 1, 8, HAKIOS_QRTR_NODE_ADSP, 2 };
		memcpy(raw, &h, sizeof(h));
		memcpy(raw + sizeof(h), "MDM2ADSP", 8);
		modem_sends(GLINK_DATA, 5, 3, raw, sizeof(raw), 0);
	}
	WAIT_FOR(mock_adsp_rx_count >= 2u, 1000);
	CHECK(mock_adsp_rx_count >= 2u && mock_adsp_rx[1].hdr.type == QRTR_DATA &&
	    mock_adsp_rx[1].hdr.from_node == HAKIOS_QRTR_NODE_MPSS && mock_adsp_rx[1].hdr.from_port == 0x120u &&
	    mock_adsp_rx[1].hdr.to_node == HAKIOS_QRTR_NODE_ADSP && mock_adsp_rx[1].hdr.to_port == 2u &&
	    mock_adsp_rx[1].hdr.confirm == 1u && mock_adsp_rx[1].hdr.size == 8u &&
	    memcmp(mock_adsp_rx[1].data, "MDM2ADSP", 8) == 0,
	    "MPSS -> ADSP QRTR_DATA forwarded with intact headers, confirm, and payload");

	/* 4. Inbound ADSP -> MPSS QRTR_DATA drains onto MPSS IPCRTR */
	{
		struct hakios_qrtr_bridge_pkt bpkt = {
			.type = QRTR_DATA,
			.from_node = HAKIOS_QRTR_NODE_ADSP,
			.from_port = 0x222u,
			.confirm = 1u,
			.to_node = HAKIOS_QRTR_NODE_MPSS,
			.to_port = 1u,
			.size = 8u,
		};
		CHECK(hakios_mpss_qrtr_forward(&bpkt, "ADSP2MDM") == 0, "hakios_mpss_qrtr_forward queued ADSP->MPSS packet");
	}
	got = 0;
	for (unsigned waited = 0; got < 1 && waited < 2000; waited += 5) {
		usleep(5000);
		got += modem_read_data_packets(pkts + got, lens + got, 16 - got);
	}
	CHECK(got >= 1u, "MPSS received bridged ADSP->MPSS QRTR_DATA");
	if (got >= 1u) {
		struct qrtr_header h;
		memcpy(&h, pkts[0], sizeof(h));
		CHECK(h.type == QRTR_DATA && h.from_node == HAKIOS_QRTR_NODE_ADSP && h.from_port == 0x222u &&
		    h.to_node == HAKIOS_QRTR_NODE_MPSS && h.to_port == 1u && h.confirm == 1u &&
		    h.size == 8u && memcmp(pkts[0] + sizeof(h), "ADSP2MDM", 8) == 0,
		    "ADSP -> MPSS QRTR_DATA delivered with intact headers, confirm, and payload");
	}

	/* 5. Replay & lookup of MPSS's 66:180 server back to ADSP */
	{
		unsigned before = mock_adsp_rx_count;
		unsigned replayed = hakios_mpss_qrtr_replay_servers(HAKIOS_QRTR_NODE_ADSP);
		unsigned looked = hakios_mpss_qrtr_lookup_servers(HAKIOS_QRTR_NODE_ADSP, 66u, 0u);
		CHECK(replayed >= 1u && looked == 1u && mock_adsp_rx_count == before + replayed + 1u,
		    "MPSS replay (%u) and lookup (%u) emitted 66:180 to ADSP", replayed, looked);
	}

	link_stop();
	CHECK(!link_runs, "link_stop cleanly stopped MPSS bridge");
}


static void
wms_ims_send_and_mt_ack(void)
{
	struct hakios_qrtr_port port;
	uint32_t intent[2] = { 0x800, 120 };
	uint8_t p[256];
	size_t n;
	uint16_t sz = 0, msg, tx1;
	const uint8_t *v;
	bool saw_event_rep = false, saw_routes = false, saw_ind_reg = false;
	unsigned list_count = 0;

	phone();
	shared_memory();
	glink_queues();
	link_taken_up();
	channel_opened(4);
	for (unsigned i = 0; i < 20; i++) {
		intent[1] = 120 + i;
		modem_says(GLINK_INTENT, 4, 1, intent, sizeof(intent));
	}
	pump();
	memset(&port, 0, sizeof(port));
	port.number = 24;
	wms_port = &port;
	wms_node = 0;
	wms_port_number = 0;
	wms_ims_layer = wms_ims_state = 0xff;
	voice_ims_registered = false;
	sms_head = sms_tail = 0;
	sms_received = sms_sent = sms_send_failed = sms_reference = 0;
	memset(sms_out, 0, sizeof(sms_out));

	/* 1. WMS server arrival registers event reports, transfer routes, storage lists, and IMS transport queries */
	wms_server(NULL, true, QMI_WMS, 1, 0, 0, 55);
	CHECK(wms_port_number == 55, "wms_server recorded WMS peer port 55");
	while ((n = modem_reads_qrtr(p, sizeof(p))) >= 7) {
		msg = (uint16_t)(p[3] | p[4] << 8);
		if (msg == WMS_SET_EVENT_REPORT) saw_event_rep = true;
		if (msg == WMS_SET_ROUTES) saw_routes = true;
		if (msg == WMS_INDICATION_REGISTER) saw_ind_reg = true;
		if (msg == WMS_LIST_MESSAGES) list_count++;
	}
	CHECK(saw_event_rep && saw_routes && saw_ind_reg && list_count == 2,
	    "WMS startup sent SET_EVENT_REPORT, SET_ROUTES, IND_REG, and 2x LIST_MESSAGES (got %u)", list_count);

	/* 2. Modem announces WMS IMS transport full service (0x4b IND TLV 0x01 = 4) */
	{
		uint8_t nw_ind[] = { 4, 1, 0, WMS_TRANSPORT_NW_IND & 0xff, WMS_TRANSPORT_NW_IND >> 8, 4, 0, 0x01, 1, 0, 4 };
		wms_receive(NULL, 0, 55, nw_ind, sizeof(nw_ind));
	}
	CHECK(wms_ims_state == 4, "WMS_TRANSPORT_NW_IND set wms_ims_state == 4");

	/* 3. Outgoing SMS write via /dev/hakios-sms sends WMS_RAW_SEND with TLV 0x13=1 (SMS on IMS) */
	{
		char cmd[] = "S 31000b911989674523f1000004d4f29c0e\n";
		struct uio u = { .base = cmd, .resid = sizeof(cmd) - 1, .to_kernel = true, .offset = 0 };
		CHECK(sms_write(0, &u, 0) == 0, "sms_write accepted valid SMS-SUBMIT TPDU");
	}
	n = modem_reads_qrtr(p, sizeof(p));
	CHECK(n >= 7 && (p[3] | p[4] << 8) == WMS_RAW_SEND, "sms_write sent WMS_RAW_SEND (n=%zu)", n);
	tx1 = (uint16_t)(p[1] | p[2] << 8);
	v = qmi_tlv(p, n, 0x01, &sz);
	CHECK(v && sz == 3 + 1 + 17 && v[0] == 6 && (v[1] | v[2] << 8) == 18 && v[3] == 0 && v[4] == 0x31,
	    "WMS_RAW_SEND TLV 0x01 carries GW_PP format=6, empty SMSC, and TPDU");
	v = qmi_tlv(p, n, 0x13, &sz);
	CHECK(v && sz == 1 && v[0] == 1, "WMS_RAW_SEND TLV 0x13 == 1 (SMS over IMS)");

	/* 4. Modem accepts WMS_RAW_SEND (result 0, message id 42) */
	{
		uint8_t rsp[] = {
			2, (uint8_t)tx1, (uint8_t)(tx1 >> 8), WMS_RAW_SEND & 0xff, WMS_RAW_SEND >> 8, 12, 0,
			0x02, 4, 0, 0, 0, 0, 0,
			0x01, 2, 0, 42, 0
		};
		wms_receive(NULL, 0, 55, rsp, sizeof(rsp));
	}
	CHECK(sms_sent == 1 && sms_reference == 42 && sms_send_failed == 0,
	    "WMS_RAW_SEND success incremented sms_sent=%u sms_reference=%u", sms_sent, sms_reference);

	/* 5. Incoming MT SMS over IMS (0x01 IND TLV 0x11 + TLV 0x1a=1) queues TPDU and sends IMS ACK (0x37 TLV 0x12=1) */
	{
		/* Minimal SMS-DELIVER TPDU (18 bytes) */
		uint8_t mt_ind[] = {
			4, 9, 0, WMS_SET_EVENT_REPORT & 0xff, WMS_SET_EVENT_REPORT >> 8, 33, 0,
			0x11, 26, 0,
			0,                                      /* ack_ind = 0 (ack required) */
			0x44, 0x33, 0x22, 0x11,                 /* txn_id = 0x11223344 */
			6,                                      /* format = GW_PP */
			18, 0,                                  /* TPDU len = 18 */
			0x04, 0x0b, 0x91, 0x19, 0x89, 0x67, 0x45, 0x23, 0xf1, 0x00, 0x00,
			0x62, 0x21, 0x13, 0x80, 0x61, 0x10, 0x22,
			0x1a, 1, 0, 1                           /* sms_on_ims = 1 */
		};
		wms_receive(NULL, 0, 55, mt_ind, sizeof(mt_ind));
	}
	CHECK(sms_received == 1, "MT SMS-over-IMS IND incremented sms_received=%u", sms_received);
	n = modem_reads_qrtr(p, sizeof(p));
	CHECK(n >= 7 && (p[3] | p[4] << 8) == WMS_SEND_ACK, "MT SMS IND triggered WMS_SEND_ACK (n=%zu)", n);
	v = qmi_tlv(p, n, 0x01, &sz);
	CHECK(v && sz == 6 && v[0] == 0x44 && v[1] == 0x33 && v[2] == 0x22 && v[3] == 0x11 && v[4] == 1 && v[5] == 1,
	    "WMS_SEND_ACK TLV 0x01 matches txn_id=0x11223344 domain=1 success=1");
	v = qmi_tlv(p, n, 0x12, &sz);
	CHECK(v && sz == 1 && v[0] == 1, "WMS_SEND_ACK TLV 0x12 == 1 (ACK on IMS)");
	{
		char rbuf[128] = { 0 };
		struct uio u = { .base = rbuf, .resid = sizeof(rbuf) - 1, .to_kernel = false, .offset = 0 };
		CHECK(sms_read(0, &u, 0) == 0, "sms_read succeeded");
		CHECK(strncmp(rbuf, "R ", 2) == 0 && strstr(rbuf, "040b911989674523f1000062211380611022\n") != NULL,
		    "sms_read returned expected R <time> <tpdu_hex> line");
	}

	/* 6. Temporary delivery failure (error 56, no RP cause) retries once with BIND_SUBSCRIPTION + TP-RD + alt route */
	{
		char cmd[] = "S 11000b911989674523f1000004d4f29c0e\n";
		struct uio u = { .base = cmd, .resid = sizeof(cmd) - 1, .to_kernel = true, .offset = 0 };
		CHECK(sms_write(0, &u, 0) == 0, "second sms_write accepted");
	}
	n = modem_reads_qrtr(p, sizeof(p));
	tx1 = (uint16_t)(p[1] | p[2] << 8);
	{
		uint8_t err56[] = {
			2, (uint8_t)tx1, (uint8_t)(tx1 >> 8), WMS_RAW_SEND & 0xff, WMS_RAW_SEND >> 8, 11, 0,
			0x02, 4, 0, 1, 0, WMS_ERROR_DELIVERY, 0,
			0x13, 1, 0, 0                           /* temporary failure */
		};
		wms_receive(NULL, 0, 55, err56, sizeof(err56));
	}
	n = modem_reads_qrtr(p, sizeof(p));
	CHECK(n >= 7 && (p[3] | p[4] << 8) == WMS_BIND_SUBSCRIPTION, "temp error 56 sent WMS_BIND_SUBSCRIPTION");
	n = modem_reads_qrtr(p, sizeof(p));
	CHECK(n >= 7 && (p[3] | p[4] << 8) == WMS_RAW_SEND, "temp error 56 retried WMS_RAW_SEND");
	v = qmi_tlv(p, n, 0x01, &sz);
	CHECK(v && sz >= 5 && (v[4] & 0x04) != 0, "retry set TP-RD (0x04)");
	CHECK(qmi_tlv(p, n, 0x13, &sz) == NULL && sms_send_failed == 0,
	    "retry switched from route=1 to modem choice (no TLV 0x13) without incrementing sms_send_failed");
}

static const struct {
	const char *name;
	void (*run)(void);
} scenarios[] = {
	{ "qrtr_hello_again", qrtr_hello_again },
	{ "intent_told_again", intent_told_again },
	{ "data_too_long", data_too_long },
	{ "ipa_late_answer", ipa_late_answer },
	{ "rmtfs_no_pieces", rmtfs_no_pieces },
	{ "doorbell_aop_unblock", doorbell_aop_unblock },
	{ "ipa_item_follows_fw", ipa_item_follows_fw },
	{ "rmtfs_nav_policy", rmtfs_nav_policy },
	{ "diag_q6ss_guard", diag_q6ss_guard },
	{ "rproc_bw_preserves_ddr", rproc_bw_preserves_ddr },
	{ "postmortem_scan", postmortem_scan },
	{ "android_trace_alignment", android_trace_alignment },
	{ "ipa_v52_init_driver_tlvs", ipa_v52_init_driver_tlvs },
	{ "fat16_tftp_read", fat16_tftp_read },
	{ "dms_error60_lpm_fallback", dms_error60_lpm_fallback },
	{ "wds_garnet_b0_sequence", wds_garnet_b0_sequence },
	{ "wds6_dual_stack_ipv6", wds6_dual_stack_ipv6 },
	{ "ipa_v52_filters_ex_after_0x23", ipa_v52_filters_ex_after_0x23 },
	{ "wda_v52_qmapv5_clamped", wda_v52_qmapv5_clamped },
	{ "dsd_v52_init_sequence", dsd_v52_init_sequence },
	{ "wds6_reopen_on_abort_or_no_effect", wds6_reopen_on_abort_or_no_effect },
	{ "ipa_v52_hw_init_regs", ipa_v52_hw_init_regs },
	{ "qrtr_cross_dsp_bridge", qrtr_cross_dsp_bridge },
	{ "wms_ims_send_and_mt_ack", wms_ims_send_and_mt_ack },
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
