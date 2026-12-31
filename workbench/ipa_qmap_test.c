/*
 * Host test for QMAPv1 / QMAPv5 RX framing and IPA v5.2 endpoint register programming in
 * drivers/board/ipa.c. Compiles board/ipa.c directly against fake MMIO arrays so the real
 * qmap_rx_parse() and endpoint_program() logic runs on the host.
 */
#include "fakekernel.h"
#define KERNEL 1
#define PAGE_SIZE 16384
#define vm_kern_xnu_h_skip 1
#include <sys/board/ipa.h>

extern char log_text[];
static uint8_t fake_ipa[0x4000];
static uint8_t fake_gsi[0x30000];

vm_offset_t
ml_io_map(vm_offset_t phys_addr __unused, vm_size_t size)
{
	return size <= sizeof(fake_ipa) ? (vm_offset_t)fake_ipa : (vm_offset_t)fake_gsi;
}

uint64_t kvtophys(vm_offset_t va) { return (uint64_t)va; }
void FlushPoC_DcacheRegion(vm_offset_t va __unused, size_t length __unused) { }

int kmem_alloc(void *map __unused, vm_offset_t *addrp, vm_size_t size, int flags __unused, int tag __unused)
{
	void *p = aligned_alloc(PAGE_SIZE, size);

	if (p == NULL) {
		return 1;
	}
	memset(p, 0, size);
	*addrp = (vm_offset_t)p;
	return 0;
}

#undef kalloc_type
#define kalloc_type(type, count, flags) ((type *)calloc((count), sizeof(type)))

static const struct hakios_board *test_board;
const struct hakios_board *hakios_board(void) { return test_board; }
bool hakios_board_has(uint32_t feature __unused) { return true; }

/* Stub kernel headers not present on host; board/ipa.c only needs types already in fakekernel.h. */
#pragma GCC diagnostic ignored "-Wformat"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#include "board/ipa.c"

static unsigned rx_calls;
static uint8_t last_mux;
static uint8_t last_pkt[128];
static size_t last_len;
static unsigned ack_calls;
static uint8_t last_ack[64];
static size_t last_ack_len;

static void
on_rx(uint8_t mux, const uint8_t *pkt, size_t len)
{
	rx_calls++;
	last_mux = mux;
	last_len = len < sizeof(last_pkt) ? len : sizeof(last_pkt);
	memcpy(last_pkt, pkt, last_len);
}

static void
on_ack(const uint8_t *frame, size_t frame_len, uint8_t cmd_name __unused)
{
	ack_calls++;
	last_ack_len = frame_len < sizeof(last_ack) ? frame_len : sizeof(last_ack);
	memcpy(last_ack, frame, last_ack_len);
}

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

int
main(void)
{
	uint64_t pkts = 0, v5_rx = 0, v5_drop = 0;
	unsigned out_pkts = 0;
	uint8_t ip4_payload[20] = { 0x45, 0, 0, 20, 1, 2, 3, 4, 64, 17, 0, 0, 10, 0, 0, 1, 1, 1, 1, 1 };

	/* 1. QMAPv1 normal data frame on mux 3 with 2 pad bytes */
	uint8_t v1[4 + 22] = { 0x02, 3, 0, 22 };
	memcpy(v1 + 4, ip4_payload, 20);
	qmap_rx_parse("test", v1, sizeof(v1), on_rx, on_ack, &pkts, &out_pkts, &v5_rx, &v5_drop);
	CHECK(rx_calls == 1 && last_mux == 3 && last_len == 20 && memcmp(last_pkt, ip4_payload, 20) == 0 && v5_rx == 0 && v5_drop == 0,
	    "QMAPv1 data parsed cleanly");

	/* 2. QMAPv5 frame with NEXT_HEADER (0x40) + 4B checksum extension (0x04) + 2 pad bytes */
	uint8_t v5[4 + 4 + 22] = { 0x42, 3, 0, 22, 0x04, 0x00, 0xaa, 0xbb };
	memcpy(v5 + 8, ip4_payload, 20);
	rx_calls = 0; pkts = out_pkts = v5_rx = v5_drop = 0;
	qmap_rx_parse("test", v5, sizeof(v5), on_rx, on_ack, &pkts, &out_pkts, &v5_rx, &v5_drop);
	CHECK(rx_calls == 1 && last_mux == 3 && last_len == 20 && memcmp(last_pkt, ip4_payload, 20) == 0 && v5_rx == 1 && v5_drop == 0,
	    "QMAPv5 checksum extension stripped cleanly (rx=%u len=%zu v5=%llu drop=%llu)", rx_calls, last_len,
	    (unsigned long long)v5_rx, (unsigned long long)v5_drop);

	/* 2b. QMAPv5 checksum extension 0x05 (rmnet_core.ko 0xcf5c: (byte0 >> 1) & 0x7f == 2) */
	uint8_t v5b[4 + 4 + 22] = { 0x42, 3, 0, 22, 0x05, 0x00, 0xaa, 0xbb };
	memcpy(v5b + 8, ip4_payload, 20);
	rx_calls = 0; pkts = out_pkts = v5_rx = v5_drop = 0;
	qmap_rx_parse("test", v5b, sizeof(v5b), on_rx, on_ack, &pkts, &out_pkts, &v5_rx, &v5_drop);
	CHECK(rx_calls == 1 && last_mux == 3 && last_len == 20 && memcmp(last_pkt, ip4_payload, 20) == 0 && v5_rx == 1 && v5_drop == 0,
	    "QMAPv5 ext0=0x05 accepted cleanly (rx=%u len=%zu v5=%llu drop=%llu)", rx_calls, last_len,
	    (unsigned long long)v5_rx, (unsigned long long)v5_drop);

	/* 3. Two coalesced QMAPv5 frames in one buffer */
	uint8_t two[sizeof(v5) * 2];
	memcpy(two, v5, sizeof(v5));
	memcpy(two + sizeof(v5), v5, sizeof(v5));
	two[sizeof(v5) + 1] = 2; /* second frame on mux 2 */
	rx_calls = 0; pkts = out_pkts = v5_rx = v5_drop = 0;
	qmap_rx_parse("test", two, sizeof(two), on_rx, on_ack, &pkts, &out_pkts, &v5_rx, &v5_drop);
	CHECK(rx_calls == 2 && last_mux == 2 && v5_rx == 2 && v5_drop == 0, "coalesced QMAPv5 frames both delivered");

	/* 4. Rejects: control+NEXT_HEADER, unknown extension type, truncated extension, pkt_len <= pad */
	uint8_t bad_cmd[4 + 4 + 20] = { 0xc0, 3, 0, 20, 0x04, 0, 0, 0 };
	uint8_t bad_type[4 + 4 + 20] = { 0x40, 3, 0, 20, 0x06, 0, 0, 0 };
	uint8_t bad_trunc[6] = { 0x40, 3, 0, 20, 0x04, 0 };
	uint8_t bad_pad[4 + 4 + 2] = { 0x42, 3, 0, 2, 0x04, 0, 0, 0 };
	rx_calls = 0; v5_rx = v5_drop = 0;
	qmap_rx_parse("test", bad_cmd, sizeof(bad_cmd), on_rx, on_ack, &pkts, &out_pkts, &v5_rx, &v5_drop);
	qmap_rx_parse("test", bad_type, sizeof(bad_type), on_rx, on_ack, &pkts, &out_pkts, &v5_rx, &v5_drop);
	qmap_rx_parse("test", bad_trunc, sizeof(bad_trunc), on_rx, on_ack, &pkts, &out_pkts, &v5_rx, &v5_drop);
	qmap_rx_parse("test", bad_pad, sizeof(bad_pad), on_rx, on_ack, &pkts, &out_pkts, &v5_rx, &v5_drop);
	CHECK(rx_calls == 0 && v5_rx == 0 && v5_drop == 4, "all 4 invalid QMAPv5 frames rejected (rx=%u drop=%llu)",
	    rx_calls, (unsigned long long)v5_drop);

	/* 5. QMAP control command ACK still works */
	uint8_t cmd[4 + 4] = { 0x80, 3, 0, 4, 0x01, 0x00, 0x00, 0x00 };
	qmap_rx_parse("test", cmd, sizeof(cmd), on_rx, on_ack, &pkts, &out_pkts, &v5_rx, &v5_drop);
	CHECK(ack_calls == 1 && last_ack_len == 8 && last_ack[0] == 0x80 && last_ack[4] == 1 && (last_ack[5] & 3) == 0,
	    "QMAP control command handed to ACK sender");

	/* 6. IPA v5.2 endpoint_program() register values matching live Garnet ep_reg + ipc_ipa.log */
	ipa_v5 = true;
	ipa_qmap_v5 = false;
	ipa_regs = (vm_offset_t)fake_ipa;
	lan_rx.endpoint = 11;
	modem_tx.endpoint = 2;
	modem_rx.endpoint = 18;
	endpoint_program(&modem_tx);
	endpoint_program(&modem_rx);
	CHECK(ipa_rd(ENDP_INIT_HDR_EXT(2)) == 0x080bu, "AP_MODEM_TX HDR_EXT == 0x080b (got %#x)", ipa_rd(ENDP_INIT_HDR_EXT(2)));
	CHECK(ipa_rd(ENDP_INIT_HDR_METADATA_MASK(2)) == 0x00ff0000u, "AP_MODEM_TX METADATA_MASK == 0x00ff0000 (got %#x)",
	    ipa_rd(ENDP_INIT_HDR_METADATA_MASK(2)));
	CHECK(ipa_rd(ENDP_INIT_HDR_EXT(18)) == 0x000bu, "AP_MODEM_RX HDR_EXT == 0x000b (got %#x)", ipa_rd(ENDP_INIT_HDR_EXT(18)));
	CHECK(ipa_rd(ENDP_INIT_HDR_METADATA_MASK(18)) == 0xff000000u, "AP_MODEM_RX METADATA_MASK == 0xff000000 (got %#x)",
	    ipa_rd(ENDP_INIT_HDR_METADATA_MASK(18)));
	CHECK(ipa_rd(ENDP_INIT_RSRC_GRP(18)) == 1u, "AP_MODEM_RX RSRC_GRP == 1 (got %u)", ipa_rd(ENDP_INIT_RSRC_GRP(18)));
	CHECK(ipa_rd(ENDP_INIT_MODE(2)) == 0xb0u, "AP_MODEM_TX MODE == 0xb0 (got %#x)", ipa_rd(ENDP_INIT_MODE(2)));
	CHECK(ipa_rd(ENDP_INIT_HDR(2)) == 0x200044u, "AP_MODEM_TX QMAPv1 HDR == 0x200044 (got %#x)", ipa_rd(ENDP_INIT_HDR(2)));
	CHECK(ipa_rd(ENDP_INIT_HDR(18)) == 0x2800c4u, "AP_MODEM_RX QMAPv1 HDR == 0x2800c4 (got %#x)", ipa_rd(ENDP_INIT_HDR(18)));

	/* 6b. IPA v5.2 with QMAPv5 (modem_wda_qmap=9) matches live Garnet HDR_2=0x200048 / HDR_18=0x2800c8 */
	ipa_qmap_v5 = true;
	endpoint_program(&modem_tx);
	endpoint_program(&modem_rx);
	CHECK(ipa_rd(ENDP_INIT_HDR(2)) == 0x200048u, "AP_MODEM_TX QMAPv5 HDR == 0x200048 (got %#x)", ipa_rd(ENDP_INIT_HDR(2)));
	CHECK(ipa_rd(ENDP_INIT_HDR(18)) == 0x2800c8u, "AP_MODEM_RX QMAPv5 HDR == 0x2800c8 (got %#x)", ipa_rd(ENDP_INIT_HDR(18)));
	CHECK(ipa_rd(ENDP_INIT_CFG(2)) == 0xau, "AP_MODEM_TX QMAPv5 CFG == 0xa (CS_OFFLOAD_EN=1 | META_OFF=1, got %#x)", ipa_rd(ENDP_INIT_CFG(2)));
	CHECK(ipa_rd(ENDP_INIT_CFG(18)) == 2u, "AP_MODEM_RX QMAPv5 CFG == 0x2 (CS_OFFLOAD_EN=DL, got %#x)", ipa_rd(ENDP_INIT_CFG(18)));
	ipa_qmap_v5 = false;

	/* 7. IPA v4.11 endpoint_program() remains unchanged */
	ipa_v5 = false;
	memset(fake_ipa, 0, sizeof(fake_ipa));
	lan_rx.endpoint = 9;
	modem_tx.endpoint = 2;
	modem_rx.endpoint = 16;
	endpoint_program(&modem_tx);
	endpoint_program(&modem_rx);
	CHECK(ipa_rd(ENDP_INIT_HDR_EXT(2)) == 1u, "v4.11 AP_MODEM_TX HDR_EXT stays 1 (got %#x)", ipa_rd(ENDP_INIT_HDR_EXT(2)));
	CHECK(ipa_rd(ENDP_INIT_HDR_METADATA_MASK(2)) == 0u, "v4.11 AP_MODEM_TX METADATA_MASK stays 0 (got %#x)",
	    ipa_rd(ENDP_INIT_HDR_METADATA_MASK(2)));
	CHECK(ipa_rd(ENDP_INIT_HDR_EXT(16)) == 0x0bu, "v4.11 AP_MODEM_RX HDR_EXT stays 0x0b (got %#x)", ipa_rd(ENDP_INIT_HDR_EXT(16)));

	/* 8. IPA v5.2 filter & route table image matches live Garnet ipam.ko (0x4af, 8 flt entries, 0x10001 empty) */
	uint64_t tbl[32];
	memset(tbl, 0xaa, sizeof(tbl));
	ipa_v5 = true;
	CHECK(FILTERED_ENDPOINTS == 0x4afull, "v5.2 FILTERED_ENDPOINTS == 0x4af (got %#llx)",
	    (unsigned long long)FILTERED_ENDPOINTS);
	CHECK(FILTER_ENTRIES == 8u && ROUTE_ENTRIES == 19u, "v5.2 entries 8 flt / 19 rt (got %u/%u)",
	    FILTER_ENTRIES, ROUTE_ENTRIES);
	table_image_build(tbl, 0x8dfd74000ull);
	CHECK(tbl[0] == 0ull && tbl[1] == 0x4afull, "v5.2 hdr words [0]=0 [1]=0x4af (got %#llx/%#llx)",
	    (unsigned long long)tbl[0], (unsigned long long)tbl[1]);
	for (unsigned i = 0; i < 19u; i++) {
		CHECK(tbl[2 + i] == 0x10001ull, "v5.2 entry[%u] == 0x10001 (got %#llx)",
		    i, (unsigned long long)tbl[2 + i]);
	}

	/* 9. IPA v4.11 filter & route table image remains unchanged (shifted bitmap, DDR zero_phys) */
	memset(tbl, 0xaa, sizeof(tbl));
	ipa_v5 = false;
	CHECK(FILTER_ENTRIES == 4u && ROUTE_ENTRIES == 15u, "v4.11 entries 4 flt / 15 rt (got %u/%u)",
	    FILTER_ENTRIES, ROUTE_ENTRIES);
	table_image_build(tbl, 0x8dfd74000ull);
	CHECK(tbl[0] == 0ull && tbl[1] == 0x248ull, "v4.11 hdr words [0]=0 [1]=0x248 (got %#llx/%#llx)",
	    (unsigned long long)tbl[0], (unsigned long long)tbl[1]);
	for (unsigned i = 0; i < 15u; i++) {
		CHECK(tbl[2 + i] == 0x8dfd74000ull, "v4.11 entry[%u] == zero_phys (got %#llx)",
		    i, (unsigned long long)tbl[2 + i]);
	}

	/* 10. hakios_ipa_data_setup() defaults IPA v5.2 to QMAPv5 (9) and honors modem_wda_qmap=5 override */
	{
		static struct hakios_board b52;

		memset(&b52, 0, sizeof(b52));
		b52.ipa.version = 52;
		test_board = &b52;
		ipa_v5 = false;
		ipa_qmap_v5 = false;
		ipa_regs = 0;
		gsi_regs = 0;
		ready = false;
		*(volatile uint32_t *)(fake_gsi + (0x25000 - GSI_FROM)) = 0; /* GSI disabled -> returns early after setting qmap */
		boot_args = "";
		(void)hakios_ipa_data_setup();
		CHECK(ipa_v5 && ipa_qmap_v5, "v5.2 data_setup defaults to ipa_qmap_v5=true (v5=%d qmap=%d)", ipa_v5, ipa_qmap_v5);
		boot_args = "modem_wda_qmap=5";
		(void)hakios_ipa_data_setup();
		CHECK(ipa_v5 && !ipa_qmap_v5, "modem_wda_qmap=5 overrides v5.2 to ipa_qmap_v5=false");
		boot_args = "";
		test_board = NULL;
	}

	/* 11. qmap_tx_frame() QMAPv5 UL 4-byte alignment padding + checksum header (rmnet_core.ko parity) */
	{
		const size_t lens[] = { 59, 60, 62, 69 };
		const uint8_t pads[] = { 1, 0, 2, 3 };
		uint8_t payload[80], out[128];

		for (size_t i = 0; i < sizeof(payload); i++) {
			payload[i] = (uint8_t)(0x40 + i);
		}
		for (size_t i = 0; i < sizeof(lens) / sizeof(lens[0]); i++) {
			size_t len = lens[i], pad = pads[i], pkt_len = len + pad;
			memset(out, 0xee, sizeof(out));
			size_t got = qmap_tx_frame(out, 3, payload, len, true);
			CHECK(got == 8u + pkt_len && (got & 3u) == 0u, "QMAPv5 UL len=%zu -> frame=%zu (want %zu)", len, got, 8u + pkt_len);
			CHECK(out[0] == (uint8_t)(0x40u | pad) && out[1] == 3u &&
			    out[2] == (uint8_t)(pkt_len >> 8) && out[3] == (uint8_t)pkt_len,
			    "QMAPv5 UL base hdr mismatch for len=%zu: %02x %02x %02x %02x", len, out[0], out[1], out[2], out[3]);
			CHECK(out[4] == 0x04u && out[5] == 0u && out[6] == 0u && out[7] == 0u,
			    "QMAPv5 UL csum hdr mismatch for len=%zu", len);
			CHECK(memcmp(out + 8, payload, len) == 0, "QMAPv5 UL payload preserved for len=%zu", len);
			for (size_t p = 0; p < pad; p++) {
				CHECK(out[8 + len + p] == 0u, "QMAPv5 UL pad[%zu] zeroed for len=%zu", p, len);
			}
		}
		/* QMAPv1 remains 4-byte header without padding */
		memset(out, 0xee, sizeof(out));
		size_t got1 = qmap_tx_frame(out, 3, payload, 59, false);
		CHECK(got1 == 63u && out[0] == 0u && out[1] == 3u && out[2] == 0u && out[3] == 59u &&
		    memcmp(out + 4, payload, 59) == 0, "QMAPv1 UL stays 4 B unpadded");
	}

	/* 12. Throughput sizing invariants: modem_tx=128 slots, AGGR_LIMIT_KB=14 fits 16 KB page with 1508 B packet */
	CHECK(modem_tx.slots == 128u, "modem_tx.slots == 128 (got %u)", modem_tx.slots);
	CHECK(AGGR_LIMIT_KB * 1024u + 1508u <= RECEIVE_BUFFER, "AGGR_LIMIT_KB=%u fits RECEIVE_BUFFER=%u", AGGR_LIMIT_KB, RECEIVE_BUFFER);

	fprintf(stderr, "%-24s %s\n", "ipa_qmap_v52", failures ? "FAILED" : "ok");
	return failures ? 1 : 0;
}
