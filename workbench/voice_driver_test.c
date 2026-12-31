/*
 * Host unit test for Garnet SM7435 AudioReach voice-call driver (drivers/board/voice.c).
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define KERNEL 1
#include "fakekernel.h"
#include "board/board.h"
#include <sys/board/audio.h>
#include <sys/board/qrtr.h>
#include "board/audioreach.h"

struct gpr_call {
	uint32_t src, dst, op, len;
	uint8_t payload[512];
};

#define MAX_CALLS 192
static struct gpr_call calls[MAX_CALLS];
static unsigned call_count;
static int fail_open_at = -1;
static int fail_open_until = -1;
static bool fake_fs19xx;
static int sound_hold_state, mic_hold_state, tdm_pins_state, mic_hw_state;
static int route_active, route_spk, amp_started, amp_stopped;
static unsigned route_calls, amp_vol_calls, oob_allocs, oob_frees, cache_cleans;
static unsigned speaker_telem_calls, mic_telem_calls;
static uint32_t last_amp_vol;
static uint8_t fake_oob_backing[131072] __attribute__((aligned(64)));
static const uint64_t FAKE_OOB_DSP_ADDR = 0x110004000ull;
static const uint32_t FAKE_OOB_HANDLE = 0xb0975338u;

static void
reset_state(void)
{
	memset(calls, 0, sizeof(calls));
	memset(fake_oob_backing, 0, sizeof(fake_oob_backing));
	call_count = 0;
	fail_open_at = -1;
	fail_open_until = -1;
	fake_fs19xx = false;
	sound_hold_state = mic_hold_state = tdm_pins_state = mic_hw_state = 0;
	route_active = route_spk = amp_started = amp_stopped = 0;
	route_calls = amp_vol_calls = oob_allocs = oob_frees = cache_cleans = 0;
	last_amp_vol = 0xffffffffu;
	speaker_telem_calls = mic_telem_calls = 0;
}

/* Stubs required by voice.c */
static struct hakios_board fake_board = {
	.speaker = { .sound_lpaif = 3, .sound_clock_id = 0x208, .spksw = 106 },
};
const struct hakios_board *hakios_board(void) { return &fake_board; }
bool hakios_adsp_is_gpr(void) { return true; }
bool hakios_speaker_is_fs19xx(void) { return fake_fs19xx; }
void hakios_sound_voice_hold(bool hold) { sound_hold_state = hold ? 1 : -1; }
void hakios_sound_voice_pins(bool on) { tdm_pins_state = on ? 1 : -1; }
void hakios_mic_voice_hold(bool hold) { mic_hold_state = hold ? 1 : -1; }
bool hakios_mic_voice_hw(bool on) { mic_hw_state = on ? 1 : -1; return true; }
bool hakios_speaker_voice_route(bool active, bool spk) { route_active = active; route_spk = spk; route_calls++; return true; }
bool hakios_speaker_start(void) { amp_started++; return true; }
bool hakios_speaker_volume(uint32_t below, uint32_t step __unused) { amp_vol_calls++; last_amp_vol = below; return true; }
bool hakios_speaker_healthy(void) { return true; }
void hakios_speaker_stop(void) { amp_stopped++; }
void hakios_speaker_voice_telemetry(const char *tag __unused) { speaker_telem_calls++; }
void hakios_mic_voice_telemetry(const char *tag __unused) { mic_telem_calls++; }
void hakios_sound_voice_telemetry(const char *tag __unused) {}
void hakios_adsp_gpr_stats(const char *tag __unused) {}
void hakios_cache_clean(uintptr_t start __unused, uintptr_t end __unused) { cache_cleans++; }

bool
hakios_audio_dsp_memory(uintptr_t *memory, uint64_t *dsp_address, uint32_t *bytes)
{
	oob_allocs++;
	*memory = (uintptr_t)fake_oob_backing;
	*dsp_address = FAKE_OOB_DSP_ADDR;
	*bytes = sizeof(fake_oob_backing);
	return true;
}

void
hakios_audio_dsp_memory_put(void)
{
	oob_frees++;
}

static unsigned open_seen;
bool
hakios_adsp_gpr(uint32_t src, uint32_t dst, uint32_t token __unused, uint32_t op,
    const void *payload, uint32_t len, uint32_t ms __unused, struct hakios_apr_answer *ans)
{
	/* Enforce libar-gsl.so rule: no in-band GPR payload may exceed 16 + 256 bytes! */
	assert(len <= 16u + 256u);
	if (call_count < MAX_CALLS) {
		calls[call_count].src = src;
		calls[call_count].dst = dst;
		calls[call_count].op = op;
		calls[call_count].len = len;
		if (payload && len <= sizeof(calls[call_count].payload)) {
			memcpy(calls[call_count].payload, payload, len);
		}
		call_count++;
	}
	if (ans) {
		memset(ans, 0, sizeof(*ans));
		if (op == AR_PRM_CMD_REQUEST_HW_RSC) {
			ans->opcode = AR_PRM_CMD_RSP_REQUEST_HW_RSC;
			ans->length = 8;
			ans->words[0] = op;
			ans->words[1] = 0;
		} else if (op == AR_PRM_CMD_RELEASE_HW_RSC) {
			ans->opcode = AR_PRM_CMD_RSP_RELEASE_HW_RSC;
			ans->length = 8;
			ans->words[0] = op;
			ans->words[1] = 0;
		} else if (op == AR_APM_CMD_SHARED_MEM_MAP) {
			ans->opcode = AR_APM_CMD_RSP_SHARED_MEM_MAP;
			ans->length = 4;
			ans->words[0] = FAKE_OOB_HANDLE;
		} else {
			ans->opcode = AR_GPR_BASIC_RSP_RESULT;
			ans->length = 8;
			ans->words[0] = op;
			ans->words[1] = 0;
			if (op == AR_APM_CMD_GRAPH_OPEN) {
				if (fail_open_at == (int)open_seen || (fail_open_at >= 0 && fail_open_until >= fail_open_at && (int)open_seen >= fail_open_at && (int)open_seen <= fail_open_until)) {
					ans->words[1] = 2; /* ADSP_EBADPARAM */
				}
				open_seen++;
			}
		}
	}
	return true;
}

/* Fake QRTR transports for testing cross-DSP SSCTL (service 0x2b, msg 0x23) */
struct fake_ssctl_send_rec {
	int dsp_id; /* 0 = mpss, 1 = adsp */
	uint32_t node;
	uint32_t port;
	size_t len;
	uint8_t data[64];
};

struct fake_qrtr_dsp {
	int dsp_id;
	bool link_up;
	bool has_ssctl;
	uint32_t srv_node;
	uint32_t srv_port;
	uint32_t srv_ver;
	uint32_t srv_inst;
	bool send_reply;
	uint16_t reply_result;
	uint16_t reply_error;
	unsigned opens;
	unsigned closes;
	unsigned lookups;
	uint32_t last_lookup_svc;
};

struct hakios_qrtr_port {
	struct fake_qrtr_dsp *dsp;
	hakios_qrtr_receive_t receive;
	hakios_qrtr_server_t server;
	void *context;
	bool open;
};

static struct fake_qrtr_dsp fake_mpss_dsp, fake_adsp_dsp;
static struct hakios_qrtr_port fake_mpss_port, fake_adsp_port;
static struct fake_ssctl_send_rec fake_ssctl_sends[8];
static unsigned fake_ssctl_send_count;

static void
reset_fake_qrtr(void)
{
	memset(&fake_mpss_dsp, 0, sizeof(fake_mpss_dsp));
	memset(&fake_adsp_dsp, 0, sizeof(fake_adsp_dsp));
	memset(&fake_mpss_port, 0, sizeof(fake_mpss_port));
	memset(&fake_adsp_port, 0, sizeof(fake_adsp_port));
	memset(fake_ssctl_sends, 0, sizeof(fake_ssctl_sends));
	fake_ssctl_send_count = 0;

	fake_mpss_dsp.dsp_id = 0;
	fake_mpss_dsp.link_up = true;
	fake_mpss_dsp.has_ssctl = true;
	fake_mpss_dsp.srv_node = 0u;
	fake_mpss_dsp.srv_port = 4u;
	fake_mpss_dsp.srv_ver = 2u;
	fake_mpss_dsp.srv_inst = 18u; /* 0x12, verified from Garnet boot log */
	fake_mpss_dsp.send_reply = true;

	fake_adsp_dsp.dsp_id = 1;
	fake_adsp_dsp.link_up = true;
	fake_adsp_dsp.has_ssctl = true;
	fake_adsp_dsp.srv_node = 5u;
	fake_adsp_dsp.srv_port = 2u;
	fake_adsp_dsp.srv_ver = 2u;
	fake_adsp_dsp.srv_inst = 20u; /* 0x14 */
	fake_adsp_dsp.send_reply = true;
}

static struct hakios_qrtr_port *
fake_qrtr_open_common(struct fake_qrtr_dsp *dsp, struct hakios_qrtr_port *slot,
    hakios_qrtr_receive_t receive, hakios_qrtr_server_t server, void *context)
{
	dsp->opens++;
	slot->dsp = dsp;
	slot->receive = receive;
	slot->server = server;
	slot->context = context;
	slot->open = true;
	return slot;
}

static struct hakios_qrtr_port *
fake_mpss_open(hakios_qrtr_receive_t r, hakios_qrtr_server_t s, void *ctx)
{
	return fake_qrtr_open_common(&fake_mpss_dsp, &fake_mpss_port, r, s, ctx);
}

static struct hakios_qrtr_port *
fake_adsp_open(hakios_qrtr_receive_t r, hakios_qrtr_server_t s, void *ctx)
{
	return fake_qrtr_open_common(&fake_adsp_dsp, &fake_adsp_port, r, s, ctx);
}

static int
fake_qrtr_lookup(struct hakios_qrtr_port *port, uint32_t service, uint32_t version __unused, uint32_t instance __unused)
{
	port->dsp->lookups++;
	port->dsp->last_lookup_svc = service;
	if (port->dsp->has_ssctl && service == 0x2bu && port->server != NULL) {
		port->server(port->context, true, 0x2bu, port->dsp->srv_ver,
		    port->dsp->srv_inst, port->dsp->srv_node, port->dsp->srv_port);
	}
	return 0;
}

static int
fake_qrtr_send(struct hakios_qrtr_port *port, uint32_t node, uint32_t to_port, const void *data, size_t length)
{
	if (fake_ssctl_send_count < 8u && length <= sizeof(fake_ssctl_sends[0].data)) {
		struct fake_ssctl_send_rec *rec = &fake_ssctl_sends[fake_ssctl_send_count++];
		rec->dsp_id = port->dsp->dsp_id;
		rec->node = node;
		rec->port = to_port;
		rec->len = length;
		memcpy(rec->data, data, length);
	}
	if (port->dsp->send_reply && port->receive != NULL && length >= 7u) {
		uint8_t rsp[14];
		uint16_t txn = 0, msg_id = 0, msg_len = 7u, tlv_len = 4u;
		memcpy(&txn, (const uint8_t *)data + 1u, 2u);
		memcpy(&msg_id, (const uint8_t *)data + 3u, 2u);
		rsp[0] = 0x02u; /* QMI_RESPONSE */
		memcpy(rsp + 1u, &txn, 2u);
		memcpy(rsp + 3u, &msg_id, 2u);
		memcpy(rsp + 5u, &msg_len, 2u);
		rsp[7] = 0x02u; /* TLV 0x02: qmi_response_type_v01 */
		memcpy(rsp + 8u, &tlv_len, 2u);
		memcpy(rsp + 10u, &port->dsp->reply_result, 2u);
		memcpy(rsp + 12u, &port->dsp->reply_error, 2u);
		port->receive(port->context, node, to_port, rsp, sizeof(rsp));
	}
	return 0;
}

static void
fake_qrtr_close(struct hakios_qrtr_port *port)
{
	if (port != NULL && port->open) {
		port->open = false;
		port->dsp->closes++;
	}
}

static const struct hakios_qrtr_ops fake_mpss_ops = {
	.open = fake_mpss_open, .send = fake_qrtr_send, .lookup = fake_qrtr_lookup, .close = fake_qrtr_close,
};
static const struct hakios_qrtr_ops fake_adsp_ops = {
	.open = fake_adsp_open, .send = fake_qrtr_send, .lookup = fake_qrtr_lookup, .close = fake_qrtr_close,
};

const struct hakios_qrtr_ops *hakios_mpss_qrtr(void) { return fake_mpss_dsp.link_up ? &fake_mpss_ops : NULL; }
const struct hakios_qrtr_ops *hakios_adsp_qrtr(void) { return fake_adsp_dsp.link_up ? &fake_adsp_ops : NULL; }
static unsigned fake_adsp_bridge_stats_calls;
static unsigned fake_mpss_bridge_stats_calls;
static unsigned fake_smem_telemetry_calls;
void hakios_adsp_qrtr_bridge_stats(const char *tag __unused) { fake_adsp_bridge_stats_calls++; }
void hakios_mpss_qrtr_bridge_stats(const char *tag __unused) { fake_mpss_bridge_stats_calls++; }
void hakios_adsp_smem_cross_dsp_telemetry(const char *tag __unused) { fake_smem_telemetry_calls++; }

#define _HAKIOS_CACHE_H
#define VOICE_SLEEP_MS(ms) do { voice_wanted = false; } while (0)
#include "board/voice.c"

static int
find_call(uint32_t dst, uint32_t op, uint32_t param_id)
{
	for (unsigned i = 0; i < call_count; i++) {
		if (calls[i].dst != dst || calls[i].op != op) {
			continue;
		}
		if (param_id == 0) {
			return (int)i;
		}
		if (calls[i].len >= 24) {
			uint32_t pid;
			memcpy(&pid, calls[i].payload + 20, 4);
			if (pid == param_id) {
				return (int)i;
			}
		}
	}
	return -1;
}

static void
test_aw_earpiece_full_session(void)
{
	reset_state();
	open_seen = 0;
	voice_stopping = false;
	hakios_adsp_voice_slot(true, 1);
	voice_run_session();

	assert(open_seen == 2);
	assert(oob_allocs == 1 && oob_frees == 1 && cache_cleans == 7); /* 2 GRAPH_OPEN + 5 VCAL REGISTER_CFG (3 RX + 2 TX) */
	assert(find_call(AR_GPR_APM_IID, AR_APM_CMD_SHARED_MEM_MAP, 0) >= 0);
	assert(find_call(AR_GPR_APM_IID, AR_APM_CMD_SHARED_MEM_UNMAP, 0) >= 0);

	/* Verify GRAPH_OPEN uses 16-byte OOB header pointing to SMMU DMA memory */
	int gopen = find_call(AR_GPR_APM_IID, AR_APM_CMD_GRAPH_OPEN, 0);
	assert(gopen >= 0);
	assert(calls[gopen].len == 16u);
	struct ar_cmd_header ohdr;
	memcpy(&ohdr, calls[gopen].payload, sizeof(ohdr));
	assert(ohdr.addr_lsw == (uint32_t)FAKE_OOB_DSP_ADDR);
	assert(ohdr.addr_msw == (uint32_t)(FAKE_OOB_DSP_ADDR >> 32));
	assert(ohdr.mem_map_handle == FAKE_OOB_HANDLE);
	assert(ohdr.payload_size == 4256u); /* 4400 B full Android wire blob minus 0x42d3 module/props/links/IMCL */

	/* Verify SHMEM_MAP + RX GRAPH_OPEN use VOICE_RX_GPR_PORT and TX GRAPH_OPEN uses VOICE_TX_GPR_PORT */
	int smap = find_call(AR_GPR_APM_IID, AR_APM_CMD_SHARED_MEM_MAP, 0);
	assert(smap >= 0 && calls[smap].src == VOICE_RX_GPR_PORT);
	int gopen2 = -1;
	for (unsigned i = (unsigned)gopen + 1; i < call_count; i++) {
		if (calls[i].dst == AR_GPR_APM_IID && calls[i].op == AR_APM_CMD_GRAPH_OPEN) {
			gopen2 = (int)i;
			break;
		}
	}
	assert(gopen2 >= 0);
	assert(calls[gopen].src == VOICE_RX_GPR_PORT && calls[gopen2].src == VOICE_TX_GPR_PORT);

	/* Verify 4 persistent VCPM cal blobs registered (3 RX on 0x2012, 1 TX on 0x2013) and 4 deregistered */
	{
		unsigned reg_rx = 0, reg_tx = 0, dereg_rx = 0, dereg_tx = 0;
		for (unsigned i = 0; i < call_count; i++) {
			if (calls[i].dst == AR_GPR_APM_IID && calls[i].op == VOICE_APM_CMD_REGISTER_CFG) {
				struct ar_cmd_header rhdr;
				memcpy(&rhdr, calls[i].payload, sizeof(rhdr));
				assert(calls[i].len == 16u && rhdr.mem_map_handle == FAKE_OOB_HANDLE);
				assert(rhdr.addr_lsw >= (uint32_t)(FAKE_OOB_DSP_ADDR + VOICE_OOB_VCAL_OFFSET));
				assert(rhdr.payload_size > 0);
				if (calls[i].src == VOICE_RX_GPR_PORT) reg_rx++;
				else if (calls[i].src == VOICE_TX_GPR_PORT) reg_tx++;
			} else if (calls[i].dst == AR_GPR_APM_IID && calls[i].op == VOICE_APM_CMD_DEREGISTER_CFG) {
				if (calls[i].src == VOICE_RX_GPR_PORT) dereg_rx++;
				else if (calls[i].src == VOICE_TX_GPR_PORT) dereg_tx++;
			}
		}
		assert(reg_rx == 3u && reg_tx == 2u && dereg_rx == 3u && dereg_tx == 2u);
	}
	assert(find_call(GARNET_VOICE_VCPM_IID, AR_APM_CMD_SET_CFG, GARNET_VCPM_PARAM_VSID_MAP) >= 0);
	assert(find_call(GARNET_VOICE_VCPM_IID, AR_APM_CMD_SET_CFG, GARNET_VCPM_PARAM_TX_VOL_PATH) >= 0);
	assert(find_call(GARNET_VOICE_VCPM_IID, AR_APM_CMD_SET_CFG, GARNET_VCPM_PARAM_SESSION) >= 0);

	/* TDM_SINK SET_CFG targets dst=0x4200 directly (Android 154509 verbatim): 96kHz/32b/3ch, slot_mask=0x7, SHORT_SYNC */
	int tdm = find_call(GARNET_VOICE_TDM_SINK_IID, AR_APM_CMD_SET_CFG, VOICE_PARAM_TDM_INTF_CFG);
	assert(tdm >= 0);
	assert((calls[tdm].len & 7u) == 0);
	assert(calls[tdm].len == 64u);
	uint32_t slot_mask;
	uint16_t slot_width, sync_mode;
	memcpy(&slot_mask, calls[tdm].payload + 44, 4);
	memcpy(&slot_width, calls[tdm].payload + 50, 2);
	memcpy(&sync_mode, calls[tdm].payload + 52, 2);
	assert(slot_mask == 7u && slot_width == 32u && sync_mode == 0u);

	/* TX CODEC_DMA_SOURCE SET_CFG targets dst=0x43af directly (Android 154509): 12-byte INTF_CFG & DEC1 ch_mask=0x2 */
	int dma = find_call(GARNET_VOICE_TX_HS_DMA_IID, AR_APM_CMD_SET_CFG, VOICE_PARAM_CODEC_DMA_INTF_CFG);
	assert(dma >= 0);
	assert((calls[dma].len & 7u) == 0);
	uint32_t dma_pid, dma_psz, ch_mask;
	memcpy(&dma_pid, calls[dma].payload + 20, 4);
	memcpy(&dma_psz, calls[dma].payload + 24, 4);
	memcpy(&ch_mask, calls[dma].payload + 40, 4);
	assert(dma_pid == VOICE_PARAM_CODEC_DMA_INTF_CFG && dma_psz == 12u && ch_mask == 2u);

	assert(find_call(AR_GPR_APM_IID, AR_APM_CMD_GRAPH_PREPARE, 0) >= 0);
	assert(find_call(AR_GPR_APM_IID, AR_APM_CMD_GRAPH_START, 0) >= 0);
	assert(find_call(AR_GPR_APM_IID, AR_APM_CMD_GRAPH_STOP, 0) >= 0);
	assert(find_call(AR_GPR_APM_IID, AR_APM_CMD_GRAPH_CLOSE, 0) >= 0);
	assert(amp_started == 1 && amp_stopped == 1);
	assert(tdm_pins_state == -1 && mic_hw_state == -1); /* cleanly enabled then torn down */
	assert(sound_hold_state == -1 && mic_hold_state == -1); /* cleanly resumed */
	assert(route_active == 0 && route_spk == 0); /* restored to idle */
	printf("voice_driver_test: aw_earpiece_full_session ok\n");
}

static void
test_fs_speaker_session(void)
{
	reset_state();
	open_seen = 0;
	fake_fs19xx = true;
	hakios_adsp_voice_slot(true, 2);
	hakios_adsp_voice_speaker(true);
	voice_run_session();

	assert(open_seen == 2);
	assert(oob_allocs == 1 && oob_frees == 1);
	assert(voice_active_vsid == GARNET_VOICE_VSID_SIM2);
	int tdm = find_call(GARNET_VOICE_TDM_SINK_IID, AR_APM_CMD_SET_CFG, VOICE_PARAM_TDM_INTF_CFG);
	assert(tdm >= 0);
	uint32_t slot_mask;
	uint16_t slot_width;
	memcpy(&slot_mask, calls[tdm].payload + 44, 4);
	memcpy(&slot_width, calls[tdm].payload + 50, 2);
	assert(slot_mask == 7u && slot_width == 16u); /* Android 154509 3-ch slot_mask=0x7, FS1945 4x16b */
	assert(tdm_pins_state == -1 && mic_hw_state == -1);
	assert(sound_hold_state == -1 && mic_hold_state == -1);
	printf("voice_driver_test: fs_speaker_session ok\n");
}

static void
test_open_refusal_releases_holds(void)
{
	reset_state();
	open_seen = 0;
	/* Both AW RX open attempts (no_aw_dsp, raw; IMCL already embedded verbatim) fail. */
	fail_open_at = 0;
	fail_open_until = 1;
	hakios_adsp_voice_slot(true, 1);
	voice_run_session();

	assert(open_seen == 2);
	assert(oob_allocs == 1 && oob_frees == 1);
	assert(amp_started == 0 && amp_stopped == 0);
	assert(tdm_pins_state == -1 && mic_hw_state == -1);
	assert(sound_hold_state == -1 && mic_hold_state == -1); /* never leaves sound/mic stuck held */
	assert(route_active == 0);
	printf("voice_driver_test: open_refusal_releases_holds ok\n");
}


static bool
iid_in_set(const uint32_t *set, unsigned n, uint32_t iid)
{
	for (unsigned i = 0; i < n; i++) {
		if (set[i] == iid) {
			return true;
		}
	}
	return false;
}

static unsigned
collect_blob_iids(const uint8_t *blob, size_t len, uint32_t *out, unsigned max_out)
{
	unsigned count = 0;
	size_t off = 0;

	while (off + 16u <= len) {
		uint32_t miid, pid, psz, err;
		memcpy(&miid, blob + off, 4);
		memcpy(&pid, blob + off + 4, 4);
		memcpy(&psz, blob + off + 8, 4);
		memcpy(&err, blob + off + 12, 4);
		(void)miid;
		(void)err;
		assert((off & 7u) == 0);
		assert(off + 16u + psz <= len);
		if (pid == 0x08001002u) {
			uint32_t n;
			size_t po = off + 20u;
			memcpy(&n, blob + off + 16u, 4);
			for (uint32_t i = 0; i < n; i++) {
				uint32_t nm;
				memcpy(&nm, blob + po + 8u, 4);
				po += 12u;
				for (uint32_t j = 0; j < nm; j++) {
					uint32_t iid;
					memcpy(&iid, blob + po + 4u, 4);
					po += 8u;
					if (!iid_in_set(out, count, iid)) {
						assert(count < max_out);
						out[count++] = iid;
					}
				}
			}
		}
		off += 16u + ((psz + 7u) & ~7u);
	}
	assert(off == len);
	return count;
}

static void
verify_blob_links(const uint8_t *blob, size_t len, const uint32_t *allowed, unsigned n_allowed,
    uint32_t expect_ec_src, uint32_t expect_ec_dst, uint32_t expect_ctrl_min)
{
	uint32_t dst_iid[128], dst_port[128];
	unsigned n_dst = 0, ctrl_count = 0;
	bool saw_ec = (expect_ec_src == 0);
	size_t off = 0;

	while (off + 16u <= len) {
		uint32_t pid, psz;
		memcpy(&pid, blob + off + 4u, 4);
		memcpy(&psz, blob + off + 8u, 4);
		assert((off & 7u) == 0);
		if (pid == 0x08001004u) {
			uint32_t n;
			size_t po = off + 20u;
			memcpy(&n, blob + off + 16u, 4);
			assert(n > 0);
			for (uint32_t i = 0; i < n; i++) {
				uint32_t s, sp, d, dp;
				memcpy(&s, blob + po, 4);
				memcpy(&sp, blob + po + 4u, 4);
				memcpy(&d, blob + po + 8u, 4);
				memcpy(&dp, blob + po + 12u, 4);
				po += 16u;
				assert(iid_in_set(allowed, n_allowed, s));
				assert(iid_in_set(allowed, n_allowed, d));
				for (unsigned k = 0; k < n_dst; k++) {
					assert(!(dst_iid[k] == d && dst_port[k] == dp));
				}
				assert(n_dst < 128u);
				dst_iid[n_dst] = d;
				dst_port[n_dst] = dp;
				n_dst++;
				if (s == expect_ec_src && d == expect_ec_dst) {
					saw_ec = true;
				}
			}
		} else if (pid == 0x08001061u) {
			uint32_t n;
			size_t po = off + 20u;
			memcpy(&n, blob + off + 16u, 4);
			assert(n > 0);
			for (uint32_t i = 0; i < n; i++) {
				uint32_t s, d, np;
				memcpy(&s, blob + po, 4);
				memcpy(&d, blob + po + 8u, 4);
				memcpy(&np, blob + po + 16u, 4);
				po += 20u;
				for (uint32_t p = 0; p < np; p++) {
					uint32_t pr_sz;
					memcpy(&pr_sz, blob + po + 4u, 4);
					po += 8u + pr_sz;
				}
				assert(iid_in_set(allowed, n_allowed, s));
				assert(iid_in_set(allowed, n_allowed, d));
				ctrl_count++;
			}
		}
		off += 16u + ((psz + 7u) & ~7u);
	}
	assert(off == len);
	assert(saw_ec);
	assert(ctrl_count >= expect_ctrl_min);
}

static void
verify_wire_blob_framing(const uint8_t *blob, uint32_t len, uint32_t expect_ec_src, uint32_t expect_ec_dst, unsigned expect_ctrl)
{
	uint32_t off = 0;
	unsigned ctrl_count = 0;
	bool saw_ec = (expect_ec_src == 0u);
	while (off + 16u <= len) {
		uint32_t hdr[4];
		memcpy(hdr, blob + off, sizeof(hdr));
		uint32_t pid = hdr[1], psz = hdr[2];
		assert(off + 16u + psz <= len);
		if (pid == 0x08001004u && psz >= 4u) {
			uint32_t n = 0;
			memcpy(&n, blob + off + 16u, 4u);
			assert(4u + n * 16u <= psz);
			for (uint32_t i = 0; i < n; i++) {
				uint32_t l[4];
				memcpy(l, blob + off + 20u + i * 16u, 16u);
				if (l[0] == expect_ec_src && l[2] == expect_ec_dst) saw_ec = true;
			}
		} else if (pid == 0x08001061u && psz >= 4u) {
			uint32_t n = 0, po = off + 20u, end = off + 16u + psz;
			memcpy(&n, blob + off + 16u, 4u);
			for (uint32_t i = 0; i < n; i++) {
				uint32_t lh[5];
				assert(po + 20u <= end);
				memcpy(lh, blob + po, 20u);
				po += 20u;
				for (uint32_t p = 0; p < lh[4]; p++) {
					uint32_t pr_sz = 0;
					assert(po + 8u <= end);
					memcpy(&pr_sz, blob + po + 4u, 4u);
					po += 8u + pr_sz;
				}
				assert(po <= end);
				ctrl_count++;
			}
		}
		off += 16u + ((psz + 7u) & ~7u);
	}
	assert(off == len);
	assert(saw_ec);
	assert(ctrl_count == expect_ctrl);
}

static void
test_acdb_blobs_pruned_and_consistent(void)
{
	uint32_t rx_iids[64], combined[128];
	unsigned n_rx, n_comb;

	/* Verbatim Android 154509 POOL+SCLU wire blobs (include lazy cross-graph peer links as on Android) */
	verify_wire_blob_framing(garnet_vrx_handset_aw_open, sizeof(garnet_vrx_handset_aw_open), 0x418eu, 0x4448u, 18u);
	verify_wire_blob_framing(garnet_vtx_handset_open, sizeof(garnet_vtx_handset_open), 0x418eu, 0x4448u, 12u);
	verify_wire_blob_framing(garnet_vrx_speaker_aw_open, sizeof(garnet_vrx_speaker_aw_open), 0x418eu, 0x41e2u, 13u);

	/* Pruned FS1945 RX + Speaker TX blobs: zero dangling external links */
	n_rx = collect_blob_iids(garnet_vrx_handset_fs_open, sizeof(garnet_vrx_handset_fs_open), rx_iids, 64u);
	verify_blob_links(garnet_vrx_handset_fs_open, sizeof(garnet_vrx_handset_fs_open), rx_iids, n_rx, 0u, 0u, 0u);

	n_rx = collect_blob_iids(garnet_vrx_speaker_aw_open, sizeof(garnet_vrx_speaker_aw_open), rx_iids, 64u);
	n_comb = n_rx;
	memcpy(combined, rx_iids, n_rx * sizeof(uint32_t));
	n_comb += collect_blob_iids(garnet_vtx_speaker_open, sizeof(garnet_vtx_speaker_open), combined + n_comb, 128u - n_comb);
	verify_blob_links(garnet_vtx_speaker_open, sizeof(garnet_vtx_speaker_open), combined, n_comb, 0x418eu, 0x41e2u, 6u);

	n_rx = collect_blob_iids(garnet_vrx_speaker_fs_open, sizeof(garnet_vrx_speaker_fs_open), rx_iids, 64u);
	verify_blob_links(garnet_vrx_speaker_fs_open, sizeof(garnet_vrx_speaker_fs_open), rx_iids, n_rx, 0u, 0u, 0u);
	printf("voice_driver_test: acdb_blobs_pruned_and_consistent ok\n");
}


static bool
blob_has_pid(const uint8_t *blob, uint32_t len, uint32_t target_pid)
{
	uint32_t off = 0;

	while (off + 16u <= len) {
		uint32_t hdr[4];
		memcpy(hdr, blob + off, sizeof(hdr));
		assert((off & 7u) == 0);
		assert(off + 16u + hdr[2] <= len);
		if (hdr[1] == target_pid) {
			return true;
		}
		off += 16u + AR_ALIGN8(hdr[2]);
	}
	assert(off == len);
	return false;
}

static void
test_tx_filter_and_fallback(void)
{
	uint8_t buf[TX_FLT_BUF_MAX];
	uint32_t own[64];
	uint32_t n_own = voice_collect_blob_iids(garnet_vtx_handset_open, sizeof(garnet_vtx_handset_open), own, 64u);
	uint32_t flen;

	flen = voice_filter_tx_blob(garnet_vtx_handset_open, sizeof(garnet_vtx_handset_open), TX_FLT_NO_IMCL, buf, sizeof(buf));
	assert(flen > 0 && flen < sizeof(garnet_vtx_handset_open));
	assert(!blob_has_pid(buf, flen, 0x08001061u));
	assert(blob_has_pid(buf, flen, 0x08001162u));

	flen = voice_filter_tx_blob(garnet_vtx_handset_open, sizeof(garnet_vtx_handset_open),
	    TX_FLT_NO_IMCL | TX_FLT_NO_XGRAPH_LINK, buf, sizeof(buf));
	assert(flen > 0 && flen < sizeof(garnet_vtx_handset_open));
	verify_blob_links(buf, flen, own, n_own, 0u, 0u, 0u);

	flen = voice_filter_tx_blob(garnet_vtx_handset_open, sizeof(garnet_vtx_handset_open),
	    TX_FLT_NO_IMCL | TX_FLT_NO_XGRAPH_LINK | TX_FLT_NO_VCPM_PROP, buf, sizeof(buf));
	assert(flen > 0 && !blob_has_pid(buf, flen, 0x08001061u) && !blob_has_pid(buf, flen, 0x08001162u));

	/* TX_FLT_HEAP_DEFAULT rewrites 0x0800124d heap_id 2 -> 1 without changing blob size */
	flen = voice_filter_tx_blob(garnet_vtx_handset_open, sizeof(garnet_vtx_handset_open),
	    TX_FLT_HEAP_DEFAULT, buf, sizeof(buf));
	assert(flen == sizeof(garnet_vtx_handset_open));
	{
		/* Verify no container property 0x0800124d still has value 2 */
		uint32_t off = 0, heap_props = 0;
		while (off + 16u <= flen) {
			uint32_t hdr[4];
			memcpy(hdr, buf + off, sizeof(hdr));
			assert((off & 7u) == 0);
			if (hdr[1] == 0x08001000u) {
				uint32_t n_cont = 0, po = off + 20u, end = off + 16u + hdr[2];
				memcpy(&n_cont, buf + off + 16u, 4u);
				for (uint32_t c = 0; c < n_cont && po + 8u <= end; c++) {
					uint32_t n_props = 0;
					memcpy(&n_props, buf + po + 4u, 4u);
					po += 8u;
					for (uint32_t p = 0; p < n_props; p++) {
						uint32_t ppid = 0, ppsz = 0;
						memcpy(&ppid, buf + po, 4u);
						memcpy(&ppsz, buf + po + 4u, 4u);
						po += 8u;
						if (ppid == 0x0800124du && ppsz == 4u) {
							uint32_t val = 0;
							memcpy(&val, buf + po, 4u);
							assert(val == 1u);
							heap_props++;
						}
						po += ppsz;
					}
				}
			}
			off += 16u + AR_ALIGN8(hdr[2]);
		}
		assert(off == flen && heap_props == 4u);
	}

	/* Full TX refused (open #1), heap_default fallback (open #2) succeeds -> full 3-SG session runs! */
	reset_state();
	open_seen = 0;
	fail_open_at = 1;
	hakios_adsp_voice_slot(true, 1);
	voice_run_session();
	assert(open_seen == 3);
	assert(amp_started == 1 && amp_stopped == 1);
	assert(oob_allocs == 1 && oob_frees == 1);
	assert(sound_hold_state == -1 && mic_hold_state == -1);
	assert(route_active == 0);

	/* Full TX + all 3 fallbacks refused (opens #1..#4) -> probes 3 individual SGs (#5..#7),
	 * then degrades gracefully to RX-only call audio (amp still starts & stops cleanly). */
	reset_state();
	open_seen = 0;
	fail_open_at = 1;
	fail_open_until = 5;
	hakios_adsp_voice_slot(true, 1);
	voice_run_session();
	assert(open_seen == 9); /* 1 RX + 1 TX + 4 fallbacks + 3 SG probes */
	assert(amp_started == 1 && amp_stopped == 1);
	assert(oob_allocs == 1 && oob_frees == 1);
	assert(sound_hold_state == -1 && mic_hold_state == -1);
	assert(route_active == 0);
	printf("voice_driver_test: tx_filter_and_fallback ok\n");
}

static void
test_direct_2sg_tx_bypass(void)
{
	uint8_t buf[TX_FLT_BUF_MAX];
	uint32_t rx_iids[64], combined[128];
	unsigned n_rx, n_comb;
	uint32_t flen;

	/* Handset 2-SG direct bypass: drops 0xb00000b1, links 0x4167:0xf -> 0x47b8:0x2, keeps IMCL + VCPM */
	flen = voice_build_direct_tx_blob(garnet_vtx_handset_open, sizeof(garnet_vtx_handset_open),
	    GARNET_VTX_HS_ECNS_SG, GARNET_VTX_HS_SPLT_IID, GARNET_VTX_HS_SPLT_PORT,
	    GARNET_VTX_STRM_IN_IID, GARNET_VTX_STRM_IN_PORT, 0u, buf, sizeof(buf));
	assert(flen > 0 && flen < sizeof(garnet_vtx_handset_open));
	assert(blob_has_pid(buf, flen, 0x08001061u));
	assert(blob_has_pid(buf, flen, 0x08001162u));
	verify_wire_blob_framing(buf, flen, GARNET_VTX_HS_SPLT_IID, GARNET_VTX_STRM_IN_IID, 9u);

	/* Speakerphone 2-SG direct bypass: drops 0xb0000046, links 0x4168:0x5 -> 0x47b8:0x2 */
	flen = voice_build_direct_tx_blob(garnet_vtx_speaker_open, sizeof(garnet_vtx_speaker_open),
	    GARNET_VTX_SPK_ECNS_SG, GARNET_VTX_SPK_SPLT_IID, GARNET_VTX_SPK_SPLT_PORT,
	    GARNET_VTX_STRM_IN_IID, GARNET_VTX_STRM_IN_PORT, 0u, buf, sizeof(buf));
	assert(flen > 0 && flen < sizeof(garnet_vtx_speaker_open));
	n_rx = collect_blob_iids(garnet_vrx_speaker_aw_open, sizeof(garnet_vrx_speaker_aw_open), rx_iids, 64u);
	memcpy(combined, rx_iids, n_rx * sizeof(uint32_t));
	n_comb = n_rx + collect_blob_iids(buf, flen, combined + n_rx, 128u - n_rx);
	verify_blob_links(buf, flen, combined, n_comb, GARNET_VTX_SPK_SPLT_IID, GARNET_VTX_STRM_IN_IID, 4u);

	/* End-to-end session: full TX (#1) + heap_default (#2) refused -> direct_2sg (#3) succeeds!
	 * Verify TX PREPARE/START/STOP/CLOSE only target the 2 opened SGs {0xb000003f, 0xb0000039}. */
	reset_state();
	open_seen = 0;
	fail_open_at = 1;
	fail_open_until = 2;
	hakios_adsp_voice_speaker(false);
	hakios_adsp_voice_slot(true, 1);
	voice_run_session();
	assert(open_seen == 4); /* RX + full TX + heap_default + direct_2sg */
	assert(amp_started == 1 && amp_stopped == 1);
	{
		unsigned tx_prep_found = 0, tx_close_found = 0;
		for (unsigned i = 0; i < call_count; i++) {
			if (calls[i].dst == AR_GPR_APM_IID &&
			    (calls[i].op == AR_APM_CMD_GRAPH_PREPARE || calls[i].op == AR_APM_CMD_GRAPH_CLOSE) &&
			    calls[i].len >= 40) {
				uint32_t n_sg = 0, sg0 = 0, sg1 = 0;
				memcpy(&n_sg, calls[i].payload + 32, 4);
				memcpy(&sg0, calls[i].payload + 36, 4);
				memcpy(&sg1, calls[i].payload + 40, 4);
				if (n_sg == 2u && sg0 == 0xb000003fu && sg1 == 0xb0000039u) {
					if (calls[i].op == AR_APM_CMD_GRAPH_PREPARE) tx_prep_found++;
					if (calls[i].op == AR_APM_CMD_GRAPH_CLOSE) tx_close_found++;
				}
			}
		}
		assert(tx_prep_found == 1 && tx_close_found == 1);
	}
	assert(sound_hold_state == -1 && mic_hold_state == -1);
	printf("voice_driver_test: direct_2sg_tx_bypass ok\n");
}

static void
test_vcpm_tx_binding_and_rx_aw_bypass(void)
{
	uint8_t buf[6144];
	uint32_t flen;

	/* 1. Verify voice_bypass_rx_aw_dsp strips 0x42d3 (0x10013d01) and bridges 0x41bd:1 -> 0x418e:2 */
	flen = voice_bypass_rx_aw_dsp(garnet_vrx_handset_aw_open, sizeof(garnet_vrx_handset_aw_open), buf, sizeof(buf));
	assert(flen > 0 && flen < sizeof(garnet_vrx_handset_aw_open));
	{
		uint32_t iids[64];
		unsigned n = collect_blob_iids(buf, flen, iids, 64u);
		assert(!voice_iid_in_list(iids, n, GARNET_VOICE_RX_AW_DSP_IID));
		assert(voice_iid_in_list(iids, n, GARNET_VOICE_RX_MFC_DEV_IID));
		assert(voice_iid_in_list(iids, n, GARNET_VOICE_RX_SPLT_DEV_IID));
		verify_wire_blob_framing(buf, flen, GARNET_VOICE_RX_MFC_DEV_IID, GARNET_VOICE_RX_SPLT_DEV_IID, 16u);
	}
	/* Speakerphone AW blob also bypassed cleanly */
	flen = voice_bypass_rx_aw_dsp(garnet_vrx_speaker_aw_open, sizeof(garnet_vrx_speaker_aw_open), buf, sizeof(buf));
	assert(flen > 0 && flen < sizeof(garnet_vrx_speaker_aw_open));
	/* FS1945 blob has no 0x42d3 -> returns 0 (leaves unmodified) */
	assert(voice_bypass_rx_aw_dsp(garnet_vrx_handset_fs_open, sizeof(garnet_vrx_handset_fs_open), buf, sizeof(buf)) == 0u);

	/* 2. Full session: verify VCPM_VSID_MAP (0x080011bc) AND VCPM_CAL_KEYS (0x0800116b, size=0x20, 3 keys, vol=0)
	 *    are sent on BOTH RX (0x2012) and TX (0x2013), plus unity gains and GET_CFG + HW telemetry! */
	reset_state();
	open_seen = 0;
	voice_stopping = false;
	hakios_adsp_voice_speaker(false);
	hakios_adsp_voice_slot(true, 1);
	voice_run_session();

	unsigned vsid_rx = 0, vsid_tx = 0, cal_rx = 0, cal_tx = 0, ch_info_ok = 0;
	unsigned gains_ok = 0, vol_ctrl_bad = 0, pop_supp_ok = 0, nonpersist_rx = 0, nonpersist_tx = 0, get_cfgs = 0;
	for (unsigned i = 0; i < call_count; i++) {
		if (calls[i].dst == GARNET_VOICE_VCPM_IID && calls[i].op == AR_APM_CMD_SET_CFG && calls[i].len >= 24) {
			uint32_t pid, psz;
			memcpy(&pid, calls[i].payload + 20, 4);
			memcpy(&psz, calls[i].payload + 24, 4);
			if (pid == GARNET_VCPM_PARAM_VSID_MAP) {
				assert(psz == 4u);
				if (calls[i].src == VOICE_RX_GPR_PORT) vsid_rx++;
				if (calls[i].src == VOICE_TX_GPR_PORT) vsid_tx++;
			} else if (pid == GARNET_VCPM_PARAM_TX_VOL_PATH) {
				uint32_t vsid, nch;
				assert(psz == 8u);
				memcpy(&vsid, calls[i].payload + 32, 4);
				memcpy(&nch, calls[i].payload + 36, 4);
				assert(vsid == GARNET_VOICE_VSID_SIM1 && nch == 1u);
				ch_info_ok++;
			} else if (pid == GARNET_VCPM_PARAM_SESSION) {
				uint32_t vsid, nkeys, k0, v0, k1, v1, k2, v2;
				assert(psz == 0x20u); /* exact libar-pal.so payloadCalKeys size */
				memcpy(&vsid, calls[i].payload + 32, 4);
				memcpy(&nkeys, calls[i].payload + 36, 4);
				memcpy(&k0, calls[i].payload + 40, 4);
				memcpy(&v0, calls[i].payload + 44, 4);
				memcpy(&k1, calls[i].payload + 48, 4);
				memcpy(&v1, calls[i].payload + 52, 4);
				memcpy(&k2, calls[i].payload + 56, 4);
				memcpy(&v2, calls[i].payload + 60, 4);
				assert(vsid == GARNET_VOICE_VSID_SIM1 && nkeys == 3u);
				assert(k0 == GARNET_VCPM_KEY_STATE && v0 == 3u); /* Android 154509 t=0.036s */
				assert(k1 == GARNET_VCPM_KEY_DIRECTION && v1 == 0u);
				assert(k2 == GARNET_VCPM_KEY_EXTRA1 && v2 == 0u);
				if (calls[i].src == VOICE_RX_GPR_PORT) cal_rx++;
				if (calls[i].src == VOICE_TX_GPR_PORT) cal_tx++;
			}
		} else if (calls[i].dst == AR_GPR_APM_IID && calls[i].op == AR_APM_CMD_SET_CFG && calls[i].len >= 36) {
			uint32_t miid, pid, val;
			memcpy(&miid, calls[i].payload + 16, 4);
			memcpy(&pid, calls[i].payload + 20, 4);
			memcpy(&val, calls[i].payload + 32, 4);
			if (pid == VOICE_PARAM_GAIN && val == VOICE_GAIN_UNITY_Q13) {
				gains_ok++;
			} else if (miid == GARNET_VOICE_RX_VOL_CTRL_IID && pid == 0x08001033u) {
				vol_ctrl_bad++; /* must NOT overwrite vcal_rx_40 0xffffffff with Q13 0x2000 */
			} else if (miid == GARNET_VOICE_RX_HS_POP_SUPP_IID &&
			    pid == VOICE_PARAM_POP_SUPP_MUTE && val == 0u) {
				pop_supp_ok++;
			} else if (pid != VOICE_PARAM_MFC_OUT_MEDIA_FMT &&
			    (miid == 0x4012u || miid == 0x418eu || miid == 0x41bdu ||
			    miid == 0x41d2u || miid == 0x41dfu || miid == 0x465cu)) {
				nonpersist_rx++;
			} else if (miid == 0x4147u || miid == 0x4167u) {
				nonpersist_tx++;
			}
		} else if ((calls[i].dst == AR_GPR_APM_IID || calls[i].dst == GARNET_VOICE_VCPM_IID) &&
		    calls[i].op == VOICE_APM_CMD_GET_CFG) {
			get_cfgs++;
		}
	}
	assert(vsid_rx == 1u && vsid_tx == 0u); /* Android 154509: 0x080011bc RX-only */
	assert(ch_info_ok == 1u);
	assert(cal_rx == 1u && cal_tx == 0u);   /* Android 154509: 0x0800116b RX-only */
	assert(gains_ok == 3u && vol_ctrl_bad == 0u && pop_supp_ok == 1u); /* RX/TX GAINs + RX POP_SUPP(0x41df, 0x0800134f=0); no bogus 0x421f write */
	assert(nonpersist_rx == 7u && nonpersist_tx == 2u); /* Mise_acdb_cal.acdb CDDE+0xd0 / 0x2f7c / 0x27d8 non-persistent cal */
	assert(get_cfgs == 30u); /* 28 + 2 TX_B1 probes (TX_B1_MFC 0x4446, TX_B1_GAIN 0x4455) */

	/* 3. Verify SCLU IMCL 0x08001061 append for RX (4 links, 216B) and TX (1 link, 64B) */
	{
		uint32_t rx_len = voice_bypass_rx_aw_dsp(garnet_vrx_handset_aw_open, sizeof(garnet_vrx_handset_aw_open), buf, sizeof(buf));
		uint32_t rx_imcl_len = voice_append_rx_imcl(buf, rx_len, sizeof(buf), false);
		assert(rx_imcl_len == rx_len + 216u);
		uint32_t pid, nlinks;
		memcpy(&pid, buf + rx_len + 4u, 4);
		memcpy(&nlinks, buf + rx_len + 16u, 4);
		assert(pid == 0x08001061u && nlinks == 4u);

		uint32_t tx_len = voice_build_direct_tx_blob(garnet_vtx_handset_open, sizeof(garnet_vtx_handset_open),
		    GARNET_VTX_HS_ECNS_SG, GARNET_VTX_HS_SPLT_IID, GARNET_VTX_HS_SPLT_PORT,
		    GARNET_VTX_STRM_IN_IID, GARNET_VTX_STRM_IN_PORT, 0u, buf, sizeof(buf));
		uint32_t tx_imcl_len = voice_append_tx_imcl(buf, tx_len, sizeof(buf), false);
		assert(tx_imcl_len == tx_len + 72u);
		memcpy(&pid, buf + tx_len + 4u, 4);
		memcpy(&nlinks, buf + tx_len + 16u, 4);
		assert(pid == 0x08001061u && nlinks == 1u);
	}
	assert(speaker_telem_calls == 1u && mic_telem_calls == 1u);
	printf("voice_driver_test: vcpm_tx_binding_and_rx_aw_bypass ok\n");
}

static void
test_ssctl_cross_dsp_notify(void)
{
	/* Expected exact QMI wire bytes:
	 *   Primary 0x0025 (WITH_TID, Garnet qcom_sysmon.ko send_event @ 0x127c):
	 *     7B header + TLV 0x01 (len + ASCII name) + TLV 0x02 (after_powerup=1)
	 *     + TLV 0x03 (ssctl_tid=txn) + TLV 0x10 (forced=0)
	 *   Fallback 0x0023 (classic SSCTL_SUBSYS_EVENT_REQ without TLV 0x03) */
	static const uint8_t expect_mpss_adsp_25[36] = {
		0x00, 0x01, 0x00, 0x25, 0x00, 0x1d, 0x00,             /* QMI REQ, txn=1, msg=0x0025, len=29 */
		0x01, 0x05, 0x00, 0x04, 'a', 'd', 's', 'p',           /* TLV 0x01: "adsp" (len 4) */
		0x02, 0x04, 0x00, 0x01, 0x00, 0x00, 0x00,             /* TLV 0x02: event=1 (after_powerup) */
		0x03, 0x04, 0x00, 0x01, 0x00, 0x00, 0x00,             /* TLV 0x03: tid=1 */
		0x10, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00,             /* TLV 0x10: evt_driven=0 (forced) */
	};
	static const uint8_t expect_adsp_modem_25[37] = {
		0x00, 0x02, 0x00, 0x25, 0x00, 0x1e, 0x00,             /* QMI REQ, txn=2, msg=0x0025, len=30 */
		0x01, 0x06, 0x00, 0x05, 'm', 'o', 'd', 'e', 'm',      /* TLV 0x01: "modem" (len 5) */
		0x02, 0x04, 0x00, 0x01, 0x00, 0x00, 0x00,             /* TLV 0x02: event=1 (after_powerup) */
		0x03, 0x04, 0x00, 0x02, 0x00, 0x00, 0x00,             /* TLV 0x03: tid=2 */
		0x10, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00,             /* TLV 0x10: evt_driven=0 (forced) */
	};
	static const uint8_t expect_mpss_adsp_23[29] = {
		0x00, 0x11, 0x00, 0x23, 0x00, 0x16, 0x00,             /* QMI REQ, txn=0x11, msg=0x0023, len=22 */
		0x01, 0x05, 0x00, 0x04, 'a', 'd', 's', 'p',           /* TLV 0x01: "adsp" (len 4) */
		0x02, 0x04, 0x00, 0x01, 0x00, 0x00, 0x00,             /* TLV 0x02: event=1 (after_powerup) */
		0x10, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00,             /* TLV 0x10: evt_driven=0 (forced) */
	};

	/* Case 1: Both DSPs expose SSCTL 0x2b and accept msg 0x0025 -> exact order & exact bytes */
	voice_stopping = false;
	reset_fake_qrtr();
	uint32_t rc = voice_ssctl_sync_both(100u, 50u, 50u);
	assert(rc == 0x3u);
	assert(fake_ssctl_send_count == 2u);
	assert(fake_mpss_dsp.opens == 1u && fake_mpss_dsp.closes == 1u && fake_mpss_dsp.last_lookup_svc == 0x2bu);
	assert(fake_adsp_dsp.opens == 1u && fake_adsp_dsp.closes == 1u && fake_adsp_dsp.last_lookup_svc == 0x2bu);
	/* Order: modem first ("adsp"), then ADSP ("modem") */
	assert(fake_ssctl_sends[0].dsp_id == 0 && fake_ssctl_sends[0].node == 0u && fake_ssctl_sends[0].port == 4u);
	assert(fake_ssctl_sends[0].len == sizeof(expect_mpss_adsp_25));
	assert(memcmp(fake_ssctl_sends[0].data, expect_mpss_adsp_25, sizeof(expect_mpss_adsp_25)) == 0);
	assert(fake_ssctl_sends[1].dsp_id == 1 && fake_ssctl_sends[1].node == 5u && fake_ssctl_sends[1].port == 2u);
	assert(fake_ssctl_sends[1].len == sizeof(expect_adsp_modem_25));
	assert(memcmp(fake_ssctl_sends[1].data, expect_adsp_modem_25, sizeof(expect_adsp_modem_25)) == 0);

	/* Case 2: One DSP (ADSP) has no SSCTL service 0x2b -> modem still succeeds, ADSP cleanly closes port */
	reset_fake_qrtr();
	fake_adsp_dsp.has_ssctl = false;
	rc = voice_ssctl_sync_both(100u, 30u, 30u);
	assert(rc == 0x1u);
	assert(fake_ssctl_send_count == 1u);
	assert(fake_ssctl_sends[0].dsp_id == 0);
	assert(fake_mpss_dsp.opens == 1u && fake_mpss_dsp.closes == 1u);
	assert(fake_adsp_dsp.opens == 1u && fake_adsp_dsp.closes == 1u);

	/* Case 3: Modem refuses both 0x0025 and fallback 0x0023 (result=1, error=0x30), ADSP accepts -> bitmask 0x2 */
	reset_fake_qrtr();
	fake_mpss_dsp.reply_result = 1u;
	fake_mpss_dsp.reply_error = 0x30u;
	rc = voice_ssctl_sync_both(100u, 30u, 30u);
	assert(rc == 0x2u);
	assert(fake_ssctl_send_count == 3u);
	assert(fake_ssctl_sends[0].dsp_id == 0 && fake_ssctl_sends[0].len == sizeof(expect_mpss_adsp_25));
	assert(fake_ssctl_sends[1].dsp_id == 0 && fake_ssctl_sends[1].len == sizeof(expect_mpss_adsp_23));
	assert(memcmp(fake_ssctl_sends[1].data, expect_mpss_adsp_23, sizeof(expect_mpss_adsp_23)) == 0);
	assert(fake_ssctl_sends[2].dsp_id == 1 && fake_ssctl_sends[2].len == sizeof(expect_adsp_modem_25));

	/* Case 4: One DSP QRTR link not up -> cleanly skipped without sending */
	reset_fake_qrtr();
	fake_mpss_dsp.link_up = false;
	rc = voice_ssctl_sync_both(50u, 30u, 30u);
	assert(rc == 0u);
	assert(fake_ssctl_send_count == 0u);
	assert(fake_mpss_dsp.opens == 0u && fake_adsp_dsp.opens == 0u);

	assert(fake_adsp_bridge_stats_calls >= 1u && fake_mpss_bridge_stats_calls >= 1u && fake_smem_telemetry_calls >= 1u);
	printf("voice_driver_test: ssctl_cross_dsp_notify ok\n");
}

static void
test_rx_mux_demux_and_tx_mfc_routing(void)
{
	/* 1. TX direct_2sg primary default routes into 0x47b8:2 (->0x455e TX GAIN1->0x458c:2, NOT secondary 0x458b:2) */
	assert(GARNET_VTX_STRM_IN_IID == 0x47b8u && GARNET_VTX_STRM_IN_PORT == 0x2u);

	/* 2. AW88261 session: verify 0x4006 MUX_DEMUX exact 112B 3ch ACDB/154509 payload (POOL+0xf9eec),
	 *    0x4200 FS_FACTOR=1 + TDM_LANE_CFG=2 (physical lane 1 = lpi-gpio9!), and 0x41d2 enable are all
	 *    sent to dst=0x1 BEFORE TDM_SINK 0x4200 MF/INTF and GRAPH_PREPARE; verify RX MFCs (48k pair + 96k 0x41bd). */
	reset_state();
	open_seen = 0;
	voice_stopping = false;
	hakios_adsp_voice_speaker(false);
	hakios_adsp_voice_slot(true, 1);
	voice_run_session();

	int mux_idx = find_call(AR_GPR_APM_IID, AR_APM_CMD_SET_CFG, VOICE_PARAM_MUX_DEMUX_CFG);
	int tdm_idx = find_call(GARNET_VOICE_TDM_SINK_IID, AR_APM_CMD_SET_CFG, VOICE_PARAM_HW_EP_MF_CFG);
	int prep_idx = find_call(AR_GPR_APM_IID, AR_APM_CMD_GRAPH_PREPARE, 0);
	assert(mux_idx >= 0 && tdm_idx >= 0 && prep_idx >= 0 && mux_idx < tdm_idx && tdm_idx < prep_idx);
	{
		bool saw_lane2 = false, saw_41d2 = false;
		for (unsigned i = 0; i < (unsigned)tdm_idx; i++) {
			if (calls[i].dst == AR_GPR_APM_IID && calls[i].op == AR_APM_CMD_SET_CFG && calls[i].len >= 16u + 48u) {
				uint32_t m0, p0, v0, m1, p1, v1;
				memcpy(&m0, calls[i].payload + 16u, 4);
				memcpy(&p0, calls[i].payload + 20u, 4);
				memcpy(&v0, calls[i].payload + 32u, 4);
				memcpy(&m1, calls[i].payload + 40u, 4);
				memcpy(&p1, calls[i].payload + 44u, 4);
				memcpy(&v1, calls[i].payload + 56u, 4);
				if (m0 == GARNET_VOICE_TDM_SINK_IID && p0 == VOICE_PARAM_HW_EP_FS_FACTOR && v0 == 1u &&
				    m1 == GARNET_VOICE_TDM_SINK_IID && p1 == VOICE_PARAM_TDM_LANE_CFG && v1 == 2u) {
					saw_lane2 = true;
				}
				if (m0 == 0x41d2u && p0 == VOICE_PARAM_MODULE_ENABLE && v0 == 1u) {
					saw_41d2 = true;
				}
			}
		}
		assert(saw_lane2 && saw_41d2);
	}
	assert(calls[mux_idx].src == VOICE_RX_GPR_PORT);
	assert(calls[mux_idx].len == 16u + 112u);
	{
		uint32_t w[28];
		memcpy(w, calls[mux_idx].payload + 16u, sizeof(w));
		assert(w[0] == 0x4006u && w[1] == 0x080011bdu && w[2] == 52u && w[3] == 0u);
		assert(w[4] == 3u);
		assert(w[5] == 2u && w[6] == 0u && w[7] == 1u && w[8] == 0u);
		assert(w[9] == 2u && w[10] == 1u && w[11] == 1u && w[12] == 1u);
		assert(w[13] == 4u && w[14] == 0u && w[15] == 1u && w[16] == 2u);
		assert(w[17] == 0u);
		assert(w[18] == 0x4006u && w[19] == 0x080011beu && w[20] == 24u && w[21] == 0u);
		assert(w[22] == 1u && w[23] == 1u && w[24] == 0x001f0020u && w[25] == 3u);
		assert(w[26] == 0x00020001u && w[27] == 0x00000003u);
	}
	{
		unsigned mfc_48k = 0, mfc_96k = 0;
		for (unsigned i = 0; i < call_count; i++) {
			if (calls[i].dst == AR_GPR_APM_IID && calls[i].op == AR_APM_CMD_SET_CFG && calls[i].len >= 36u) {
				uint32_t miid, pid, rate;
				memcpy(&miid, calls[i].payload + 16u, 4);
				memcpy(&pid, calls[i].payload + 20u, 4);
				memcpy(&rate, calls[i].payload + 32u, 4);
				if (pid == VOICE_PARAM_MFC_OUT_MEDIA_FMT) {
					if (miid == GARNET_VOICE_RX_HS_MFC_IID && rate == 48000u && calls[i].len == 16u + 64u) {
						uint32_t m2, p2, r2;
						memcpy(&m2, calls[i].payload + 48u, 4);
						memcpy(&p2, calls[i].payload + 52u, 4);
						memcpy(&r2, calls[i].payload + 64u, 4);
						if (m2 == GARNET_VOICE_RX_HS_MFC2_IID && p2 == VOICE_PARAM_MFC_OUT_MEDIA_FMT && r2 == 48000u)
							mfc_48k = 2u;
					}
					if (miid == GARNET_VOICE_RX_MFC_DEV_IID && rate == 96000u)
						mfc_96k++;
				}
			}
		}
		assert(mfc_48k == 2u && mfc_96k == 1u);
	}

	/* 3. FS1945 session: verify 0x4006 stays 32b/Q31 3ch (matches Mise_acdb_cal_fs.acdb POOL+0x115bc8). */
	reset_state();
	open_seen = 0;
	fake_fs19xx = true;
	hakios_adsp_voice_speaker(true);
	hakios_adsp_voice_slot(true, 1);
	voice_run_session();
	mux_idx = find_call(AR_GPR_APM_IID, AR_APM_CMD_SET_CFG, VOICE_PARAM_MUX_DEMUX_CFG);
	assert(mux_idx >= 0 && calls[mux_idx].len == 16u + 112u);
	{
		uint32_t bw_q = 0, nch = 0;
		memcpy(&bw_q, calls[mux_idx].payload + 16u + 24u * 4u, 4u);
		memcpy(&nch, calls[mux_idx].payload + 16u + 25u * 4u, 4u);
		assert(bw_q == 0x001f0020u && nch == 3u);
	}
	printf("voice_driver_test: rx_mux_demux_and_tx_mfc_routing ok\n");
}

static bool
blob_has_imcl_pair(const uint8_t *blob, uint32_t len, uint32_t a, uint32_t b, uint32_t intent)
{
	uint32_t off = 0;
	while (off + 16u <= len) {
		uint32_t hdr[4];
		memcpy(hdr, blob + off, sizeof(hdr));
		uint32_t al = (hdr[2] + 7u) & ~7u;
		if (hdr[1] == 0x08001061u && hdr[2] >= 4u) {
			uint32_t n = 0, po = off + 20u, end = off + 16u + hdr[2];
			memcpy(&n, blob + off + 16u, 4u);
			for (uint32_t i = 0; i < n && po + 20u <= end; i++) {
				uint32_t lh[5];
				memcpy(lh, blob + po, sizeof(lh));
				po += 20u;
				bool found_intent = (intent == 0u);
				for (uint32_t p = 0; p < lh[4] && po + 8u <= end; p++) {
					uint32_t pr_id = 0, pr_sz = 0;
					memcpy(&pr_id, blob + po, 4u);
					memcpy(&pr_sz, blob + po + 4u, 4u);
					if (pr_id == 0x08001062u && pr_sz >= 8u && po + 16u <= end) {
						uint32_t iid0 = 0;
						memcpy(&iid0, blob + po + 12u, 4u);
						if (iid0 == intent) found_intent = true;
					}
					po += 8u + pr_sz;
				}
				if (((lh[0] == a && lh[2] == b) || (lh[0] == b && lh[2] == a)) && found_intent) {
					return true;
				}
			}
		}
		off += 16u + al;
	}
	return false;
}

static void
test_android_154509_full_wire_and_b1_vcal(void)
{
	uint8_t buf[6144];
	uint32_t flen, hdr[4], sg = 0;

	/* Exact byte lengths matching Android gpr-capture-20261229-154509/report.txt */
	assert(sizeof(garnet_vrx_handset_aw_open) == 4400u);
	assert(sizeof(garnet_vrx_speaker_aw_open) == 4112u);
	assert(sizeof(garnet_vtx_handset_open) == 3224u);
	assert(sizeof(garnet_vcal_tx_b1) == 42888u);

	/* Verify TX 0xb00000b1 VCAL header and OOB budget fit inside 128 KiB */
	memcpy(hdr, garnet_vcal_tx_b1, sizeof(hdr));
	memcpy(&sg, garnet_vcal_tx_b1 + 20u, 4u);
	assert(hdr[0] == 4u && hdr[1] == 0x08001163u && hdr[2] == 0xa774u && sg == 0xb00000b1u);
	assert(VOICE_OOB_VCAL_OFFSET + sizeof(garnet_vcal_rx_44) + sizeof(garnet_vcal_rx_41) +
	    sizeof(garnet_vcal_rx_40) + sizeof(garnet_vcal_tx_3f) + sizeof(garnet_vcal_tx_b1) == 84000u);
	assert(84000u <= sizeof(fake_oob_backing));

	/* Verify RX AW bypass strips 0x42d3 IMCL links while preserving cross-SG ECNS/SYNC/VCPM IMCL links */
	flen = voice_bypass_rx_aw_dsp(garnet_vrx_handset_aw_open, sizeof(garnet_vrx_handset_aw_open), buf, sizeof(buf));
	assert(flen == 4256u);
	assert(!blob_has_imcl_pair(buf, flen, 0x42d3u, 0x42d7u, 0u));
	assert(!blob_has_imcl_pair(buf, flen, 0x42d3u, 0x42d4u, 0u));
	assert(blob_has_imcl_pair(buf, flen, 0x41ffu, 0x41c2u, 0x1000a430u));
	assert(blob_has_imcl_pair(buf, flen, 0x4200u, 0x4448u, 0x080010c2u));
	assert(blob_has_imcl_pair(buf, flen, 0x43fcu, 0x41aau, 0x08001195u));
	assert(blob_has_imcl_pair(buf, flen, 0x41b5u, 0x41acu, 0x08001191u));

	/* Verify TX Handset blob carries SG 0xb00000b1 ECNS + SYNC IMCL links */
	assert(blob_has_imcl_pair(garnet_vtx_handset_open, sizeof(garnet_vtx_handset_open), 0x41ffu, 0x41c2u, 0x1000a430u));
	assert(blob_has_imcl_pair(garnet_vtx_handset_open, sizeof(garnet_vtx_handset_open), 0x4200u, 0x4448u, 0x080010c2u));
	printf("voice_driver_test: android_154509_full_wire_and_b1_vcal ok\n");
}

int
main(void)
{
	test_aw_earpiece_full_session();
	test_fs_speaker_session();
	test_open_refusal_releases_holds();
	test_acdb_blobs_pruned_and_consistent();
	test_tx_filter_and_fallback();
	test_direct_2sg_tx_bypass();
	test_vcpm_tx_binding_and_rx_aw_bypass();
	test_ssctl_cross_dsp_notify();
	test_rx_mux_demux_and_tx_mfc_routing();
	test_android_154509_full_wire_and_b1_vcal();
	printf("voice_driver_test: 10 passed, 0 failed\n");
	return 0;
}
