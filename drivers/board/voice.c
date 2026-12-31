/*
 * Garnet (SM7435 / parrot) AudioReach Voice Call Audio Driver.
 *
 * Replaces the weak hakios_adsp_voice_slot() / hakios_adsp_voice_speaker() stubs in mpss.c with
 * real Garnet-hardware-truth AudioReach voice-call RX/TX graph bring-up over adsp_apps GPR:
 *   - Graph topology, subgraph IDs, module IDs, instance IDs, and inter-SG links come verbatim from
 *     Garnet's live /vendor/etc/acdbdata/Mise/Mise_acdb_cal.acdb (AW88261) and
 *     /vendor/etc/acdbdata/Mise/foursemi/Mise_acdb_cal_fs.acdb (FS1945) via garnet_voice_acdb.h.
 *   - Large APM_CMD_GRAPH_OPEN payloads (> 256 B) are ALWAYS sent out-of-band (OOB) via SMMU-mapped
 *     DMA memory (AR_APM_CMD_SHARED_MEM_MAP + 16-byte ar_cmd_header), matching libar-gsl.so
 *     gsl_apm_config_oob() (0x175f0, callers enforce payload_size > 0x100 -> OOB).
 *   - Earpiece vs speakerphone routing matches live Garnet call probe (2026-12-28):
 *       Earpiece:     spksw (GPIO 106) HIGH, 0x34 Receiver (AW88261) / Scene 15 Handset (FS1945), 0x35 OFF.
 *       Speakerphone: spksw (GPIO 106) LOW,  0x34 + 0x35 Voice/Music profile.
 *   - Coordinates with board/sound.c (hakios_sound_voice_hold, hakios_sound_voice_pins) and
 *     board/mic.c (hakios_mic_voice_hold, hakios_mic_voice_hw) for TDM LPI-GPIO pins and
 *     WCD937x + SoundWire TX (swr2) + LPASS TX macro DEC1 capture.
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include <sys/board/audio.h>
#include <sys/board/qrtr.h>

#include "kernel.h"
#include "board.h"
#include "cache.h"
#include "log.h"
#include "time.h"
#include "audioreach.h"
#include "garnet_voice_acdb.h"
#include "garnet_voice_vcal.h"

HAKIOS_DEFINE_SAY(true)

#define VOICE_RX_GPR_PORT               0x2012u         /* distinct RX/TX GSL client ports (matching ios-hyper) */
#define VOICE_TX_GPR_PORT               0x2013u
#define VOICE_GPR_PORT                  VOICE_RX_GPR_PORT
#define VOICE_APM_CMD_GET_CFG           0x01001007u
#define VOICE_APM_CMD_REGISTER_CFG      0x01001008u
#define VOICE_APM_CMD_DEREGISTER_CFG    0x01001009u
#define VOICE_PARAM_MODULE_ENABLE       0x08001026u
#define VOICE_PARAM_GAIN                0x08001035u
#define VOICE_GAIN_UNITY_Q13            0x00002000u     /* 0 dB unity gain in Q13 (matches garnet_vcal_rx_44 vol=0) */
#define GARNET_VOICE_RX_AW_DSP_IID      0x42d3u         /* 0x10013d01 Awinic SmartPA DSP in SG 0xb0000002 */
#define GARNET_VOICE_RX_AW_DSP_MID      0x10013d01u
#define VOICE_PARAM_AW_DSP_PROFILE      0x10013d11u     /* 154509 t=0.150s: 0=Receiver voice, t=70.502s: 1=Speaker/Music */
#define GARNET_VOICE_RX_SPLT_DEV_IID    0x418eu         /* 0x07001011 Splitter in SG 0xb0000002 */
#define GARNET_VOICE_RX_VOL_CTRL_IID    0x421fu         /* 0x07001018 VOL_CTRL in SG 0xb0000040 */
#define GARNET_VOICE_RX_HS_GAIN_IID     0x41d4u         /* 0x0700101b GAIN in SG 0xb0000044 */
#define GARNET_VOICE_RX_SPK_GAIN_IID    0x41bfu         /* 0x0700101b GAIN in SG 0xb0000042 */
#define GARNET_VOICE_TX_GAIN1_IID       0x455eu         /* 0x0700101b GAIN in SG 0xb000003f */
#define GARNET_VOICE_TX_GAIN2_IID       0x41aau         /* 0x0700101b GAIN in SG 0xb000003f */
#define VOICE_OOB_VCAL_OFFSET           0x2000u         /* first 8 KiB reserved for GRAPH_OPEN scratch (RX is 4400 B) */
#define VOICE_TDM_CLK_ID_DEFAULT        0x208u          /* verified on Garnet: get_tdm_clk_id = 520 */
#define VOICE_INBAND_MAX                256u            /* libar-gsl.so: payload > 0x100 MUST go OOB */
#define VOICE_PARAM_TDM_INTF_CFG        0x0800101Bu
#define VOICE_PARAM_CODEC_DMA_INTF_CFG  0x08001063u
#define VOICE_PARAM_MFC_OUT_MEDIA_FMT   0x08001024u
#define VOICE_PARAM_HW_EP_MF_CFG        0x08001017u
#define VOICE_PARAM_HW_EP_FS_FACTOR     AR_APM_PARAM_HW_EP_FS_FACTOR
#define VOICE_PARAM_HW_EP_CLK_ATTR      0x0800113Cu
#define VOICE_PARAM_TDM_LANE_CFG        0x0800106Au
#define VOICE_PARAM_VCPM_VSID_MAP       GARNET_VCPM_PARAM_VSID_MAP
#define VOICE_PARAM_VCPM_TX_VOL_PATH    GARNET_VCPM_PARAM_TX_VOL_PATH
#define VOICE_PARAM_VCPM_SESSION        GARNET_VCPM_PARAM_SESSION
#define VOICE_PARAM_HW_EP_POWER_MODE    0x08001176u
#define VOICE_PARAM_VOL_CTRL_MASTER_GAIN 0x08001033u    /* 0x07001018 (0x421f) ACDBv3 param: all 12 vcal_rx_40 entries=0xffffffff (NOT Q13) */
#define GARNET_VOICE_RX_HS_POP_SUPP_IID  0x41dfu        /* 0x07001072 Pop Suppressor in SG 0xb0000045 (tag 0xc000003a in Mise ACDB) */
#define GARNET_VOICE_RX_SPK_POP_SUPP_IID 0x41cdu        /* 0x07001072 Pop Suppressor in SG 0xb0000043 (tag 0xc000003a in Mise ACDB) */
#define VOICE_PARAM_POP_SUPP_MUTE       0x0800134Fu     /* libar-pal.so payloadPopSuppressorConfig (0x21d9c0): 0=unmute */
#define GARNET_VOICE_RX_DEC_IID         0x41b3u         /* VOICE_DEC in SG 0xb0000040 */
#define GARNET_VOICE_TX_ENC_IID         0x41aeu         /* VOICE_ENC in SG 0xb000003f */
#define GARNET_VOICE_RX_HS_VEND_IID     0x41c2u         /* 0x1000a401 vendor module in RX SG 0xb0000044 */
#define GARNET_VOICE_RX_MUX_DEMUX_IID   0x4006u         /* 0x07001098 MUX_DEMUX in RX SG 0xb0000002 (between 0x418e and 0x41d2) */
#define VOICE_PARAM_MUX_DEMUX_CFG       0x080011bdu     /* PARAM_ID_MUX_DEMUX_CONFIG (Mise ACDB POOL+0xf9eec / 154509 t=0.042s) */
#define VOICE_PARAM_MUX_DEMUX_OUT_FMT   0x080011beu     /* PARAM_ID_MUX_DEMUX_OUT_FORMAT (Mise ACDB POOL+0xf9f28 / 154509 t=0.042s) */
#define GARNET_VOICE_TX_MFC_IID         0x458bu         /* 0x07001015 VCPM-calibrated MFC in TX SG 0xb000003f (8/16/32/48 kHz) */
#define GARNET_VOICE_TX_B1_MFC_IID      0x4446u         /* 0x07001015 VCPM-calibrated 2-ch MFC in TX ECNS SG 0xb00000b1 */
#define GARNET_VOICE_TX_B1_GAIN_IID     0x4455u         /* 0x0700101b VCPM-calibrated GAIN in TX ECNS SG 0xb00000b1 */

#ifndef VOICE_SLEEP_MS
#define VOICE_SLEEP_MS(ms)              hakios_wait_ms((ms), false)
#endif

static volatile bool voice_started, voice_stopping;
static volatile bool voice_wanted, voice_speaker_want;
static volatile uint32_t voice_wanted_vsid = GARNET_VOICE_VSID_SIM1;
static volatile uint32_t voice_req_gen;
static uint32_t voice_active_vsid = GARNET_VOICE_VSID_SIM1;
static uint32_t voice_rx_rate_arg;
static uint32_t voice_reopen_route;
static uint32_t voice_rx_bypass_aw = 1u;/* 1 = bypass uncalibrated Awinic DSP 0x42d3 (0x10013d01) in RX SG 0xb0000002 */
static uint32_t voice_vcpm_vol_step = 3u;/* 154509 t=0.036s: Android sends 0x08001166=3; boot-arg voice_vcpm_vol=N */
static uint32_t voice_vcpm_hd_voice = 0u;/* 154509 t=0.036s: Android sends 0x08001167=0; boot-arg voice_vcpm_hd=N */
static uint32_t voice_tx_ch = 1u;       /* 1 = DEC1 (0x2, matches mic.c); 2 = DEC2+DEC3 (0xc, Android 154509) */
static uint32_t voice_tx_in_mfc = 0u;   /* 0 = 0x47b8:2 (primary mic->0x455e->0x458c:2); 1 = 0x458b:2 (pre-50 secondary) */
static uint32_t voice_tdm_sync = 0u;    /* 0 = SHORT_SYNC (Android 154509); 1 = LONG_SYNC (working sound.c) */
static uint32_t voice_tdm_ch = 3u;      /* 3 = 3ch/mask=0x7 (Android 154509); 2 = 2ch/mask=0x3 (working sound.c) */
static uint32_t voice_tdm_dst_apm = 0u; /* 0 = dst=0x4200 (Android 154509); 1 = dst=0x1 (working sound.c) */
static uint32_t voice_vol_below = 0;    /* 0 = nominal Receiver/Voice level; boot-arg voice_vol=N (eighths dB) */
static uint8_t voice_rx_flt_buf[6144] __attribute__((aligned(8)));

struct voice_oob_buf {
	uintptr_t mem;
	uint64_t dsp_addr;
	uint32_t bytes;
	uint32_t map_handle;
	bool held;
	bool mapped;
};

static bool
voice_oob_acquire(struct voice_oob_buf *oob)
{
	struct hakios_apr_answer ans;

	bzero(oob, sizeof(*oob));
	if (!hakios_audio_dsp_memory(&oob->mem, &oob->dsp_addr, &oob->bytes) || oob->bytes < 8192u) {
		say("voice: OOB SMMU shared memory unavailable (bytes=%u)\n", oob->bytes);
		if (oob->mem != 0) {
			hakios_audio_dsp_memory_put();
		}
		bzero(oob, sizeof(*oob));
		return false;
	}
	oob->held = true;
	bzero(&ans, sizeof(ans));
	if (!ar_apm_shmem_map_ex(VOICE_GPR_PORT, oob->dsp_addr, oob->bytes, &oob->map_handle, &ans)) {
		say("voice: OOB AR_APM_CMD_SHARED_MEM_MAP failed (opcode %#x len %u w0 %#x w1 %#x)\n",
		    ans.opcode, ans.length, ans.words[0], ans.words[1]);
		hakios_audio_dsp_memory_put();
		bzero(oob, sizeof(*oob));
		return false;
	}
	oob->mapped = true;
	say("voice: OOB shared memory ready (dsp %#llx, %u B, handle %#x)\n",
	    (unsigned long long)oob->dsp_addr, oob->bytes, oob->map_handle);
	return true;
}

static void
voice_oob_release(struct voice_oob_buf *oob)
{
	if (oob->mapped) {
		ar_apm_shmem_unmap(VOICE_GPR_PORT, oob->map_handle);
		oob->mapped = false;
	}
	if (oob->held) {
		hakios_audio_dsp_memory_put();
		oob->held = false;
	}
}

static bool
voice_gpr_set_cfg(uint32_t src_port, uint32_t dest_port, const void *params, uint32_t size, const char *what)
{
	struct {
		struct ar_cmd_header hdr;
		uint8_t data[VOICE_INBAND_MAX];
	} __attribute__((packed)) req;
	struct hakios_apr_answer ans;
	uint32_t aligned = AR_ALIGN8(size);

	if (aligned > sizeof(req.data)) {
		say("voice: %s: payload %u too large for in-band SET_CFG\n", what, size);
		return false;
	}
	bzero(&req, sizeof(req));
	req.hdr.payload_size = aligned;
	memcpy(req.data, params, size);
	bzero(&ans, sizeof(ans));
	if (!hakios_adsp_gpr(src_port, dest_port, 0, AR_APM_CMD_SET_CFG, &req, (uint32_t)sizeof(req.hdr) + aligned, 2000, &ans)) {
		say("voice: %s (dest %#x): NO ANSWER\n", what, dest_port);
		return false;
	}
	if (ans.opcode != AR_GPR_BASIC_RSP_RESULT || ans.length < 8) {
		say("voice: %s (dest %#x): unexpected opcode %#x len %u\n", what, dest_port, ans.opcode, ans.length);
		return false;
	}
	say("voice: %s (dest %#x): %s (status %#x: %s)\n", what, dest_port,
	    ans.words[1] == 0 ? "OK" : "REFUSED", ans.words[1], hakios_apr_status_name(ans.words[1]));
	return ans.words[1] == 0;
}

static void
voice_gpr_get_cfg(uint32_t src_port, uint32_t dest_port, uint32_t mod_iid, uint32_t param_id, uint32_t param_sz, const char *what)
{
	struct {
		struct ar_cmd_header hdr;
		struct ar_param_data param;
		uint8_t data[64];
	} __attribute__((packed)) req;
	struct hakios_apr_answer ans;
	uint32_t aligned = AR_ALIGN8(param_sz);

	if (aligned > sizeof(req.data)) {
		return;
	}
	bzero(&req, sizeof(req));
	req.hdr.payload_size = (uint32_t)sizeof(req.param) + aligned;
	req.param.module_iid = mod_iid;
	req.param.param_id = param_id;
	req.param.param_size = param_sz;
	bzero(&ans, sizeof(ans));
	if (!hakios_adsp_gpr(src_port, dest_port, 0, VOICE_APM_CMD_GET_CFG, &req,
	    (uint32_t)sizeof(req.hdr) + req.hdr.payload_size, 1000, &ans)) {
		say("voice: telem GET_CFG %s (iid %#x pid %#x): NO ANSWER\n", what, mod_iid, param_id);
		return;
	}
	say("voice: telem GET_CFG %s (iid %#x pid %#x): op %#x len %u w0=%#x w1=%#x w2=%#x w3=%#x w4=%#x w5=%#x\n",
	    what, mod_iid, param_id, ans.opcode, ans.length,
	    ans.words[0], ans.words[1], ans.words[2], ans.words[3], ans.words[4], ans.words[5]);
	if (ans.opcode != AR_GPR_BASIC_RSP_RESULT && ans.length > 24u) {
		uint32_t nw = (ans.length + 3u) / 4u;
		if (nw > 16u) {
			nw = 16u;
		}
		char extra[220];
		int pos = 0;
		for (uint32_t i = 6u; i < nw && pos < (int)sizeof(extra) - 16; i++) {
			pos += snprintf(extra + pos, sizeof(extra) - (size_t)pos, " w%u=%#x", i, ans.words[i]);
		}
		if (pos > 0) {
			say("voice: telem GET_CFG %s ...%s\n", what, extra);
		}
	}
}

static bool
voice_gpr_graph_open(uint32_t src_port, const struct voice_oob_buf *oob, const uint8_t *blob, uint32_t size, const char *what)
{
	struct ar_cmd_header hdr;
	struct hakios_apr_answer ans;

	if (!oob->mapped || oob->mem == 0 || size == 0 || size > oob->bytes) {
		say("voice: %s: OOB buffer invalid (mapped=%d size=%u avail=%u)\n", what, oob->mapped, size, oob->bytes);
		return false;
	}
	memcpy((void *)oob->mem, blob, size);
	hakios_cache_clean(oob->mem, oob->mem + AR_ALIGN8(size));
	bzero(&hdr, sizeof(hdr));
	hdr.addr_lsw = (uint32_t)oob->dsp_addr;
	hdr.addr_msw = (uint32_t)(oob->dsp_addr >> 32);
	hdr.mem_map_handle = oob->map_handle;
	hdr.payload_size = size;
	bzero(&ans, sizeof(ans));
	if (!hakios_adsp_gpr(src_port, AR_GPR_APM_IID, 0, AR_APM_CMD_GRAPH_OPEN, &hdr, (uint32_t)sizeof(hdr), 3000, &ans)) {
		say("voice: %s: OPEN OOB NO ANSWER (%u B, handle %#x)\n", what, size, oob->map_handle);
		return false;
	}
	if (ans.opcode != AR_GPR_BASIC_RSP_RESULT || ans.length < 8) {
		say("voice: %s: OPEN OOB unexpected opcode %#x len %u w0 %#x w1 %#x\n",
		    what, ans.opcode, ans.length, ans.words[0], ans.words[1]);
		return false;
	}
	if (ans.words[1] == 0) {
		say("voice: %s: OPEN OOB OK (%u B, handle %#x, status 0: ok)\n", what, size, oob->map_handle);
		return true;
	}
	say("voice: %s: OPEN OOB REFUSED (%u B, handle %#x, op %#x len %u w0 %#x w1 %#x: %s)\n", what,
	    size, oob->map_handle, ans.opcode, ans.length, ans.words[0], ans.words[1], hakios_apr_status_name(ans.words[1]));
	if (ans.length > 8) {
		say("voice: %s: OPEN OOB extra words: w2 %#x w3 %#x\n", what, ans.words[2], ans.words[3]);
	}
	return false;
}

#define TX_FLT_NO_IMCL          (1u << 0)
#define TX_FLT_NO_XGRAPH_LINK   (1u << 1)
#define TX_FLT_NO_VCPM_PROP     (1u << 2)
#define TX_FLT_HEAP_DEFAULT     (1u << 3)
#define TX_FLT_BUF_MAX          4096u

#define GARNET_VTX_HS_ECNS_SG   0xb00000b1u
#define GARNET_VTX_SPK_ECNS_SG  0xb0000046u
#define GARNET_VTX_HS_SPLT_IID  0x4167u
#define GARNET_VTX_HS_SPLT_PORT 0xfu
#define GARNET_VTX_SPK_SPLT_IID 0x4168u
#define GARNET_VTX_SPK_SPLT_PORT 0x5u
#define GARNET_VTX_STRM_IN_IID  0x47b8u /* Primary mic chain: 0x47b8:1->0x455e:2 (TX GAIN1)->0x458c:2->0x458d->...->0x41ae */
#define GARNET_VTX_STRM_IN_PORT 0x2u

static uint8_t voice_tx_flt_buf[TX_FLT_BUF_MAX] __attribute__((aligned(8)));

static bool
voice_iid_in_list(const uint32_t *list, uint32_t count, uint32_t iid)
{
	for (uint32_t i = 0; i < count; i++) {
		if (list[i] == iid) {
			return true;
		}
	}
	return false;
}

static uint32_t
voice_collect_blob_iids(const uint8_t *blob, uint32_t len, uint32_t *out, uint32_t max_out)
{
	uint32_t count = 0, off = 0;

	while (off + 16u <= len) {
		uint32_t hdr[4];
		uint32_t aligned;

		memcpy(hdr, blob + off, sizeof(hdr));
		aligned = AR_ALIGN8(hdr[2]);
		if (off + 16u + hdr[2] > len) {
			break;
		}
		if (hdr[1] == 0x08001002u && hdr[2] >= 4u) {
			uint32_t n_groups = 0, po = off + 20u;
			memcpy(&n_groups, blob + off + 16u, 4u);
			for (uint32_t g = 0; g < n_groups && po + 12u <= off + 16u + hdr[2]; g++) {
				uint32_t n_mods = 0;
				memcpy(&n_mods, blob + po + 8u, 4u);
				po += 12u;
				for (uint32_t m = 0; m < n_mods && po + 8u <= off + 16u + hdr[2]; m++) {
					uint32_t iid = 0;
					memcpy(&iid, blob + po + 4u, 4u);
					po += 8u;
					if (!voice_iid_in_list(out, count, iid) && count < max_out) {
						out[count++] = iid;
					}
				}
			}
		}
		if (off + 16u + aligned > len) {
			break;
		}
		off += 16u + aligned;
	}
	return count;
}

static uint32_t
voice_filter_tx_blob(const uint8_t *src, uint32_t src_len, uint32_t flags, uint8_t *dst, uint32_t dst_max)
{
	uint32_t own_iids[64];
	uint32_t n_own = voice_collect_blob_iids(src, src_len, own_iids, 64u);
	uint32_t off = 0, out = 0;

	while (off + 16u <= src_len) {
		uint32_t hdr[4];
		uint32_t aligned, chunk_sz;

		memcpy(hdr, src + off, sizeof(hdr));
		aligned = AR_ALIGN8(hdr[2]);
		chunk_sz = 16u + aligned;
		if (off + chunk_sz > src_len) {
			return 0;
		}
		if ((flags & TX_FLT_NO_IMCL) && hdr[1] == 0x08001061u) {
			off += chunk_sz;
			continue;
		}
		if ((flags & TX_FLT_NO_VCPM_PROP) && hdr[1] == 0x08001162u) {
			off += chunk_sz;
			continue;
		}
		if ((flags & TX_FLT_NO_XGRAPH_LINK) && hdr[1] == 0x08001004u && hdr[2] >= 4u) {
			uint32_t n_links = 0, kept = 0, po = off + 20u;
			uint32_t new_psz, new_aligned;

			memcpy(&n_links, src + off + 16u, 4u);
			for (uint32_t i = 0; i < n_links && po + 16u <= off + 16u + hdr[2]; i++) {
				uint32_t lnk[4];
				memcpy(lnk, src + po, sizeof(lnk));
				po += 16u;
				if (voice_iid_in_list(own_iids, n_own, lnk[0]) &&
				    voice_iid_in_list(own_iids, n_own, lnk[2])) {
					if (out + 16u + 4u + (kept + 1u) * 16u > dst_max) {
						return 0;
					}
					memcpy(dst + out + 20u + kept * 16u, lnk, sizeof(lnk));
					kept++;
				}
			}
			if (kept > 0) {
				new_psz = 4u + kept * 16u;
				new_aligned = AR_ALIGN8(new_psz);
				if (out + 16u + new_aligned > dst_max) {
					return 0;
				}
				hdr[2] = new_psz;
				memcpy(dst + out, hdr, sizeof(hdr));
				memcpy(dst + out + 16u, &kept, 4u);
				if (new_aligned > new_psz) {
					bzero(dst + out + 16u + new_psz, new_aligned - new_psz);
				}
				out += 16u + new_aligned;
			}
			off += chunk_sz;
			continue;
		}
		if (out + chunk_sz > dst_max) {
			return 0;
		}
		memcpy(dst + out, src + off, chunk_sz);
		if ((flags & TX_FLT_HEAP_DEFAULT) && hdr[1] == 0x08001000u && hdr[2] >= 4u) {
			uint32_t n_cont = 0, po = out + 20u, end = out + 16u + hdr[2];
			memcpy(&n_cont, dst + out + 16u, 4u);
			for (uint32_t c = 0; c < n_cont && po + 8u <= end; c++) {
				uint32_t n_props = 0;
				memcpy(&n_props, dst + po + 4u, 4u);
				po += 8u;
				for (uint32_t p = 0; p < n_props && po + 8u <= end; p++) {
					uint32_t ppid = 0, ppsz = 0;
					memcpy(&ppid, dst + po, 4u);
					memcpy(&ppsz, dst + po + 4u, 4u);
					po += 8u;
					if (po + ppsz > end) {
						break;
					}
					if (ppid == 0x0800124du && ppsz == 4u) {
						uint32_t heap_id = 0;
						memcpy(&heap_id, dst + po, 4u);
						if (heap_id == 2u) {
							uint32_t def_heap = 1u;
							memcpy(dst + po, &def_heap, 4u);
						}
					}
					po += ppsz;
				}
			}
		}
		out += chunk_sz;
		off += chunk_sz;
	}
	return out;
}

/*
 * Build a 2-subgraph direct TX graph by dropping the middle PP/ECNS subgraph (0xb000003e
 * handset / 0xb0000046 speakerphone), keeping the proven Device + Stream subgraphs (and
 * Stream's IMCL + VCPM_CFG), and inserting a direct inter-SG data link from the Device
 * splitter output to the Stream entry module (0x47b8:2).
 */
static uint32_t
voice_build_direct_tx_blob(const uint8_t *src, uint32_t src_len, uint32_t drop_sg,
    uint32_t link_src_iid, uint32_t link_src_port, uint32_t link_dst_iid, uint32_t link_dst_port,
    uint32_t flags, uint8_t *dst, uint32_t dst_max)
{
	uint32_t kept_iids[64];
	uint32_t n_kept = 0;
	uint32_t cur_sg = 0, off = 0, out = 0;

	/* Pass 1: collect module IIDs belonging to all kept subgraphs. */
	while (off + 16u <= src_len) {
		uint32_t hdr[4];
		uint32_t chunk_sz;

		memcpy(hdr, src + off, sizeof(hdr));
		chunk_sz = 16u + AR_ALIGN8(hdr[2]);
		if (off + chunk_sz > src_len) {
			return 0;
		}
		if (hdr[1] == 0x08001001u && hdr[2] >= 8u) {
			memcpy(&cur_sg, src + off + 20u, 4u);
		}
		if (cur_sg != drop_sg && hdr[1] == 0x08001002u && hdr[2] >= 4u) {
			uint32_t n_groups = 0, po = off + 20u, end = off + 16u + hdr[2];
			memcpy(&n_groups, src + off + 16u, 4u);
			for (uint32_t g = 0; g < n_groups && po + 12u <= end; g++) {
				uint32_t n_mods = 0;
				memcpy(&n_mods, src + po + 8u, 4u);
				po += 12u;
				for (uint32_t m = 0; m < n_mods && po + 8u <= end; m++) {
					uint32_t iid = 0;
					memcpy(&iid, src + po + 4u, 4u);
					po += 8u;
					if (!voice_iid_in_list(kept_iids, n_kept, iid) && n_kept < 64u) {
						kept_iids[n_kept++] = iid;
					}
				}
			}
		}
		off += chunk_sz;
	}
	if (!voice_iid_in_list(kept_iids, n_kept, link_src_iid) ||
	    !voice_iid_in_list(kept_iids, n_kept, link_dst_iid)) {
		return 0;
	}

	/* Pass 2: emit chunks for kept SGs, filtering out any links touching drop_sg. */
	cur_sg = 0;
	off = 0;
	while (off + 16u <= src_len) {
		uint32_t hdr[4];
		uint32_t chunk_sz;

		memcpy(hdr, src + off, sizeof(hdr));
		chunk_sz = 16u + AR_ALIGN8(hdr[2]);
		if (off + chunk_sz > src_len) {
			return 0;
		}
		if (hdr[1] == 0x08001001u && hdr[2] >= 8u) {
			memcpy(&cur_sg, src + off + 20u, 4u);
		}
		if (cur_sg == drop_sg) {
			off += chunk_sz;
			continue;
		}
		if ((flags & TX_FLT_NO_IMCL) && hdr[1] == 0x08001061u) {
			off += chunk_sz;
			continue;
		}
		if ((flags & TX_FLT_NO_VCPM_PROP) && hdr[1] == 0x08001162u) {
			off += chunk_sz;
			continue;
		}
		if (hdr[1] == 0x08001004u && hdr[2] >= 4u) {
			uint32_t n_links = 0, kept = 0, po = off + 20u, end = off + 16u + hdr[2];
			memcpy(&n_links, src + off + 16u, 4u);
			for (uint32_t i = 0; i < n_links && po + 16u <= end; i++) {
				uint32_t lnk[4];
				memcpy(lnk, src + po, sizeof(lnk));
				po += 16u;
				if (voice_iid_in_list(kept_iids, n_kept, lnk[0]) &&
				    voice_iid_in_list(kept_iids, n_kept, lnk[2])) {
					if (out + 20u + (kept + 1u) * 16u > dst_max) {
						return 0;
					}
					memcpy(dst + out + 20u + kept * 16u, lnk, sizeof(lnk));
					kept++;
				}
			}
			if (kept > 0) {
				uint32_t new_psz = 4u + kept * 16u;
				uint32_t new_aligned = AR_ALIGN8(new_psz);
				if (out + 16u + new_aligned > dst_max) {
					return 0;
				}
				hdr[2] = new_psz;
				memcpy(dst + out, hdr, sizeof(hdr));
				memcpy(dst + out + 16u, &kept, 4u);
				if (new_aligned > new_psz) {
					bzero(dst + out + 16u + new_psz, new_aligned - new_psz);
				}
				out += 16u + new_aligned;
			}
			off += chunk_sz;
			continue;
		}
		if (out + chunk_sz > dst_max) {
			return 0;
		}
		memcpy(dst + out, src + off, chunk_sz);
		out += chunk_sz;
		off += chunk_sz;
	}

	/* Append the single direct inter-SG data link (Device splitter -> TX Stream entry). */
	if (out + 40u > dst_max) {
		return 0;
	}
	{
		const uint32_t direct_chunk[10] = {
			AR_GPR_APM_IID, 0x08001004u, 20u, 0u,
			1u, link_src_iid, link_src_port, link_dst_iid, link_dst_port, 0u,
		};
		memcpy(dst + out, direct_chunk, sizeof(direct_chunk));
		out += 40u;
	}
	return out;
}

/*
 * Remove the uncalibrated Awinic SmartPA DSP module 0x42d3 (0x10013d01) from RX Device SG
 * 0xb0000002 and link 0x41bd:1 (MFC) directly to 0x418e:2 (Splitter). Returns 0 if 0x42d3
 * is not present in src (e.g. FS1945 blobs) or on bounds error.
 */
static uint32_t
voice_bypass_rx_aw_dsp(const uint8_t *src, uint32_t src_len, uint8_t *dst, uint32_t dst_max)
{
	uint32_t off = 0, out = 0;
	bool found_aw = false;

	while (off + 16u <= src_len) {
		uint32_t hdr[4];
		uint32_t chunk_sz;

		memcpy(hdr, src + off, sizeof(hdr));
		chunk_sz = 16u + AR_ALIGN8(hdr[2]);
		if (off + chunk_sz > src_len) {
			return 0;
		}
		if (hdr[1] == 0x08001002u && hdr[2] >= 4u) {
			/* MODULE_LIST: drop (0x10013d01, 0x42d3) from its container group */
			uint32_t n_groups = 0, po = off + 20u, end = off + 16u + hdr[2];
			uint32_t wo = out + 20u;
			if (wo > dst_max) {
				return 0;
			}
			memcpy(&n_groups, src + off + 16u, 4u);
			memcpy(dst + out + 16u, &n_groups, 4u);
			for (uint32_t g = 0; g < n_groups && po + 12u <= end; g++) {
				uint32_t g_hdr[3], kept_mods = 0;
				uint32_t g_wo = wo;
				memcpy(g_hdr, src + po, sizeof(g_hdr));
				po += 12u;
				if (wo + 12u > dst_max) {
					return 0;
				}
				wo += 12u;
				for (uint32_t m = 0; m < g_hdr[2] && po + 8u <= end; m++) {
					uint32_t mod[2];
					memcpy(mod, src + po, sizeof(mod));
					po += 8u;
					if (mod[0] == GARNET_VOICE_RX_AW_DSP_MID && mod[1] == GARNET_VOICE_RX_AW_DSP_IID) {
						found_aw = true;
						continue;
					}
					if (wo + 8u > dst_max) {
						return 0;
					}
					memcpy(dst + wo, mod, sizeof(mod));
					wo += 8u;
					kept_mods++;
				}
				g_hdr[2] = kept_mods;
				memcpy(dst + g_wo, g_hdr, sizeof(g_hdr));
			}
			{
				uint32_t new_psz = wo - (out + 16u);
				uint32_t new_al = AR_ALIGN8(new_psz);
				if (out + 16u + new_al > dst_max) {
					return 0;
				}
				hdr[2] = new_psz;
				memcpy(dst + out, hdr, sizeof(hdr));
				if (new_al > new_psz) {
					bzero(dst + out + 16u + new_psz, new_al - new_psz);
				}
				out += 16u + new_al;
			}
			off += chunk_sz;
			continue;
		}
		if (hdr[1] == 0x08001003u && hdr[2] >= 4u) {
			/* MODULE_PROP: drop property block for 0x42d3 */
			uint32_t n_mods = 0, kept_mods = 0, po = off + 20u, end = off + 16u + hdr[2];
			uint32_t wo = out + 20u;
			if (wo > dst_max) {
				return 0;
			}
			memcpy(&n_mods, src + off + 16u, 4u);
			for (uint32_t m = 0; m < n_mods && po + 8u <= end; m++) {
				uint32_t miid = 0, n_props = 0, m_start = po;
				memcpy(&miid, src + po, 4u);
				memcpy(&n_props, src + po + 4u, 4u);
				po += 8u;
				for (uint32_t p = 0; p < n_props && po + 8u <= end; p++) {
					uint32_t ppsz = 0;
					memcpy(&ppsz, src + po + 4u, 4u);
					po += 8u + ppsz;
				}
				if (po > end) {
					return 0;
				}
				if (miid == GARNET_VOICE_RX_AW_DSP_IID) {
					continue;
				}
				if (wo + (po - m_start) > dst_max) {
					return 0;
				}
				memcpy(dst + wo, src + m_start, po - m_start);
				wo += (po - m_start);
				kept_mods++;
			}
			{
				uint32_t new_psz = wo - (out + 16u);
				uint32_t new_al = AR_ALIGN8(new_psz);
				if (out + 16u + new_al > dst_max) {
					return 0;
				}
				hdr[2] = new_psz;
				memcpy(dst + out, hdr, sizeof(hdr));
				memcpy(dst + out + 16u, &kept_mods, 4u);
				if (new_al > new_psz) {
					bzero(dst + out + 16u + new_psz, new_al - new_psz);
				}
				out += 16u + new_al;
			}
			off += chunk_sz;
			continue;
		}
		if (hdr[1] == 0x08001004u && hdr[2] >= 4u) {
			/* MODULE_CONN: replace (0x41bd:1->0x42d3:2) + (0x42d3:1->0x418e:2) with (0x41bd:1->0x418e:2) */
			uint32_t n_links = 0, kept = 0, po = off + 20u, end = off + 16u + hdr[2];
			bool bridged = false;
			memcpy(&n_links, src + off + 16u, 4u);
			for (uint32_t i = 0; i < n_links && po + 16u <= end; i++) {
				uint32_t lnk[4];
				memcpy(lnk, src + po, sizeof(lnk));
				po += 16u;
				if (lnk[2] == GARNET_VOICE_RX_AW_DSP_IID) {
					lnk[2] = GARNET_VOICE_RX_SPLT_DEV_IID;
					lnk[3] = 2u;
					bridged = true;
				} else if (lnk[0] == GARNET_VOICE_RX_AW_DSP_IID) {
					continue;
				}
				if (out + 20u + (kept + 1u) * 16u > dst_max) {
					return 0;
				}
				memcpy(dst + out + 20u + kept * 16u, lnk, sizeof(lnk));
				kept++;
			}
			(void)bridged;
			{
				uint32_t new_psz = 4u + kept * 16u;
				uint32_t new_al = AR_ALIGN8(new_psz);
				if (out + 16u + new_al > dst_max) {
					return 0;
				}
				hdr[2] = new_psz;
				memcpy(dst + out, hdr, sizeof(hdr));
				memcpy(dst + out + 16u, &kept, 4u);
				if (new_al > new_psz) {
					bzero(dst + out + 16u + new_psz, new_al - new_psz);
				}
				out += 16u + new_al;
			}
			off += chunk_sz;
			continue;
		}
		if (hdr[1] == 0x08001061u && hdr[2] >= 4u) {
			/* IMCL: drop control links referencing stripped 0x42d3, keep all others (e.g. 0x4200<->0x4448) */
			uint32_t n_links = 0, kept = 0, po = off + 20u, end = off + 16u + hdr[2];
			uint32_t wo = out + 20u;
			if (wo > dst_max) {
				return 0;
			}
			memcpy(&n_links, src + off + 16u, 4u);
			for (uint32_t i = 0; i < n_links && po + 20u <= end; i++) {
				uint32_t l_start = po, l_hdr[5];
				memcpy(l_hdr, src + po, sizeof(l_hdr));
				po += 20u;
				for (uint32_t p = 0; p < l_hdr[4] && po + 8u <= end; p++) {
					uint32_t ppsz = 0;
					memcpy(&ppsz, src + po + 4u, 4u);
					po += 8u + ppsz;
				}
				if (po > end) {
					return 0;
				}
				if (l_hdr[0] == GARNET_VOICE_RX_AW_DSP_IID || l_hdr[2] == GARNET_VOICE_RX_AW_DSP_IID) {
					continue;
				}
				if (wo + (po - l_start) > dst_max) {
					return 0;
				}
				memcpy(dst + wo, src + l_start, po - l_start);
				wo += (po - l_start);
				kept++;
			}
			if (kept > 0) {
				uint32_t new_psz = wo - (out + 16u);
				uint32_t new_al = AR_ALIGN8(new_psz);
				if (out + 16u + new_al > dst_max) {
					return 0;
				}
				hdr[2] = new_psz;
				memcpy(dst + out, hdr, sizeof(hdr));
				memcpy(dst + out + 16u, &kept, 4u);
				if (new_al > new_psz) {
					bzero(dst + out + 16u + new_psz, new_al - new_psz);
				}
				out += 16u + new_al;
			}
			off += chunk_sz;
			continue;
		}
		if (out + chunk_sz > dst_max) {
			return 0;
		}
		memcpy(dst + out, src + off, chunk_sz);
		out += chunk_sz;
		off += chunk_sz;
	}
	return found_aw ? out : 0u;
}

static bool voice_gpr_graph_mgmt(uint32_t src_port, uint32_t opcode, const uint32_t *sgs, uint32_t n_sg, const char *what);

static bool
voice_probe_single_sg(const struct voice_oob_buf *oob, const uint8_t *tx_blob, uint32_t tx_len,
    uint32_t sg_start, uint32_t sg_end)
{
	uint32_t sub_len, sg_id = 0, out_len;
	char label[48];
	bool ok;

	if (sg_end <= sg_start || sg_end > tx_len || sg_start + 24u > sg_end) {
		return false;
	}
	memcpy(&sg_id, tx_blob + sg_start + 20u, 4u);
	sub_len = sg_end - sg_start;
	out_len = voice_filter_tx_blob(tx_blob + sg_start, sub_len,
	    TX_FLT_NO_IMCL | TX_FLT_NO_XGRAPH_LINK | TX_FLT_NO_VCPM_PROP,
	    voice_tx_flt_buf, sizeof(voice_tx_flt_buf));
	if (out_len == 0) {
		return false;
	}
	snprintf(label, sizeof(label), "TX_DIAG_SG %#x", sg_id);
	ok = voice_gpr_graph_open(VOICE_GPR_PORT, oob, voice_tx_flt_buf, out_len, label);
	if (ok) {
		(void)voice_gpr_graph_mgmt(VOICE_GPR_PORT, AR_APM_CMD_GRAPH_CLOSE, &sg_id, 1u, label);
	}
	return ok;
}

static void
voice_diag_tx_sgs(const struct voice_oob_buf *oob, const uint8_t *tx_blob, uint32_t tx_len)
{
	uint32_t off = 0, sg_start = 0;
	bool in_sg = false;

	while (off + 16u <= tx_len) {
		uint32_t hdr[4];
		uint32_t chunk_sz;

		memcpy(hdr, tx_blob + off, sizeof(hdr));
		chunk_sz = 16u + AR_ALIGN8(hdr[2]);
		if (off + chunk_sz > tx_len) {
			break;
		}
		if (hdr[1] == 0x08001001u) {
			if (in_sg) {
				(void)voice_probe_single_sg(oob, tx_blob, tx_len, sg_start, off);
			}
			sg_start = off;
			in_sg = true;
		}
		off += chunk_sz;
	}
	if (in_sg) {
		(void)voice_probe_single_sg(oob, tx_blob, tx_len, sg_start, tx_len);
	}
}

static bool
voice_gpr_graph_mgmt(uint32_t src_port, uint32_t opcode, const uint32_t *sgs, uint32_t n_sg, const char *what)
{
	struct {
		struct ar_cmd_header hdr;
		struct ar_param_data param;
		uint32_t num_sub_graphs;
		uint32_t sg_ids[8];
	} __attribute__((packed)) req;
	struct hakios_apr_answer ans;
	uint32_t param_bytes, total_bytes;

	if (n_sg == 0 || n_sg > 8) {
		return false;
	}
	bzero(&req, sizeof(req));
	param_bytes = 4u + 4u * n_sg;
	req.param.module_iid = AR_GPR_APM_IID;
	req.param.param_id = AR_APM_PARAM_SUB_GRAPH_LIST;
	req.param.param_size = param_bytes;
	req.num_sub_graphs = n_sg;
	for (uint32_t i = 0; i < n_sg; i++) {
		req.sg_ids[i] = sgs[i];
	}
	req.hdr.payload_size = AR_ALIGN8(sizeof(req.param) + param_bytes);
	total_bytes = sizeof(req.hdr) + req.hdr.payload_size;
	bzero(&ans, sizeof(ans));
	if (!hakios_adsp_gpr(src_port, AR_GPR_APM_IID, 0, opcode, &req, total_bytes, 2000, &ans)) {
		say("voice: %s: NO ANSWER (op %#x, %u SGs)\n", what, opcode, n_sg);
		return false;
	}
	if (ans.opcode != AR_GPR_BASIC_RSP_RESULT || ans.length < 8) {
		say("voice: %s: unexpected opcode %#x len %u\n", what, ans.opcode, ans.length);
		return false;
	}
	say("voice: %s: %s (op %#x, status %#x: %s)\n", what,
	    ans.words[1] == 0 ? "OK" : "REFUSED", opcode, ans.words[1], hakios_apr_status_name(ans.words[1]));
	return ans.words[1] == 0;
}

/*
 * Send PARAM_ID_VCPM_CAL_KEYS (0x0800116b) matching Garnet libar-pal.so
 * SessionAlsaVoice::payloadCalKeys() (0x266bd0, rodata 0x774c0):
 *   header = { iid=4, pid=0x0800116b, param_size=0x20, err=0 }
 *   body   = { vsid, num_keys=3, 0x08001166 (vol_idx: 0=max 0dB), 0x080011b6 (vol_boost), 0x08001167 (hd_voice) }
 */
static bool
voice_vcpm_cal_keys(uint32_t src_port, uint32_t vol_idx, uint32_t hd_voice, const char *what)
{
	const uint32_t p[] = {
		GARNET_VOICE_VCPM_IID, VOICE_PARAM_VCPM_SESSION, 0x20u, 0u,
		voice_active_vsid, 3u,
		GARNET_VCPM_KEY_STATE, vol_idx,
		GARNET_VCPM_KEY_DIRECTION, 0u,
		GARNET_VCPM_KEY_EXTRA1, hd_voice,
	};
	return voice_gpr_set_cfg(src_port, GARNET_VOICE_VCPM_IID, p, sizeof(p), what);
}


/*
 * Append Garnet Mise_acdb_cal.acdb SCLU inter-subgraph IMCL control links (0x08001061)
 * to an APM_CMD_GRAPH_OPEN payload. Without these links, MAILBOX_RX (0x41b1),
 * MAILBOX_TX (0x41b0), and RX rate-adaptation (0x41db/0x41c6) never receive
 * INTENT_ID_TIMER_DRIFT_INFO (0x08001089) / HW_EP drift (0x080010c2) from
 * TDM_SINK (0x4200) or CODEC_DMA_SOURCE (0x43af/0x43ad).
 */
struct voice_imcl_link {
	uint32_t src_iid, src_port;
	uint32_t dst_iid, dst_port;
	uint32_t intent_id;
};

static uint32_t
voice_append_imcl_links(uint8_t *buf, uint32_t cur_len, uint32_t max_len,
    const struct voice_imcl_link *links, uint32_t n_links)
{
	uint32_t body_sz = 4u + n_links * 48u;
	uint32_t aligned = AR_ALIGN8(body_sz);
	uint32_t hdr[4] = { AR_GPR_APM_IID, 0x08001061u, body_sz, 0u };
	uint32_t pos = cur_len;

	if (n_links == 0 || cur_len == 0 || cur_len + 16u + aligned > max_len) {
		return 0u;
	}
	memcpy(buf + pos, hdr, sizeof(hdr));
	pos += 16u;
	memcpy(buf + pos, &n_links, 4u);
	pos += 4u;
	for (uint32_t i = 0; i < n_links; i++) {
		uint32_t ent[12] = {
			links[i].src_iid, links[i].src_port,
			links[i].dst_iid, links[i].dst_port,
			2u,                     /* num_props */
			0x08001062u, 8u, 1u, links[i].intent_id,
			0x0800136fu, 4u, 1u,
		};
		memcpy(buf + pos, ent, sizeof(ent));
		pos += sizeof(ent);
	}
	if (aligned > body_sz) {
		bzero(buf + pos, aligned - body_sz);
		pos += aligned - body_sz;
	}
	return pos;
}

static uint32_t
voice_append_rx_imcl(uint8_t *buf, uint32_t cur_len, uint32_t max_len, bool on_speaker)
{
	static const struct voice_imcl_link hs_links[] = {
		{ 0x4200u, 0x80000002u, 0x41b1u, 0x80000000u, 0x08001089u }, /* TDM_SINK <-> MAILBOX_RX timer/drift */
		{ 0x4200u, 0x80000003u, 0x41dbu, 0xc0000003u, 0x080010c2u }, /* TDM_SINK <-> RX RAT/drift */
		{ 0x41b1u, 0x80000004u, 0x41dbu, 0xc0000001u, 0x080010c2u }, /* MAILBOX_RX <-> RX RAT/drift */
		{ 0x465au, 0xc0000001u, 0x41b1u, 0xc0000001u, 0x08001207u }, /* SG 0xb0000045 <-> MAILBOX_RX */
	};
	static const struct voice_imcl_link spk_links[] = {
		{ 0x4200u, 0x80000002u, 0x41b1u, 0x80000000u, 0x08001089u }, /* TDM_SINK <-> MAILBOX_RX timer/drift */
		{ 0x4200u, 0x80000003u, 0x41c6u, 0xc0000003u, 0x080010c2u }, /* TDM_SINK <-> RX RAT/drift */
		{ 0x41c6u, 0xc0000001u, 0x41b1u, 0x80000004u, 0x080010c2u }, /* RX RAT/drift <-> MAILBOX_RX */
		{ 0x4247u, 0xc0000001u, 0x41b1u, 0xc0000001u, 0x08001207u }, /* SG 0xb0000043 <-> MAILBOX_RX */
	};
	return voice_append_imcl_links(buf, cur_len, max_len,
	    on_speaker ? spk_links : hs_links, 4u);
}

static uint32_t
voice_append_tx_imcl(uint8_t *buf, uint32_t cur_len, uint32_t max_len, bool on_speaker)
{
	const struct voice_imcl_link link = {
		on_speaker ? GARNET_VOICE_TX_SPK_DMA_IID : GARNET_VOICE_TX_HS_DMA_IID,
		0x80000009u, 0x41b0u, 0x80000005u, 0x08001089u, /* CODEC_DMA_SOURCE <-> MAILBOX_TX timer/drift */
	};
	return voice_append_imcl_links(buf, cur_len, max_len, &link, 1u);
}

/*
 * Send Garnet Mise_acdb_cal.acdb non-persistent calibration (CDLU/CDDE/CDDO) for
 * the device and routing subgraphs (0xb0000002, 0xb0000045/43, 0xb0000039/03)
 * so SAL/MIXER (0x4012), SPLITTER (0x418e, 0x4167/68), and 0x07001072 (0x41df/41cd)
 * are initialized identically to stock Android before GRAPH_PREPARE.
 */
static void
voice_cfg_rx_nonpersist_cal(uint32_t src_port, bool on_speaker, bool fs19xx)
{
	/* SG 0xb0000002 (Mise_acdb_cal.acdb CDDE+0xd0 / 154509 t=0.006s 17144 B):
	 *   SAL/MIXER 0x4012 + SPLITTER 0x418e + DEV MFC 0x41bd + LOG 0x41d2 (0x41d2 sits right before 0x4200!) */
	static const uint32_t p_4012_a[] = {
		0x4012u, 0x08001016u, 4u, 0u, 0xffffffffu, 0u,
		0x4012u, 0x0800101eu, 4u, 0u, 1u, 0u,
		0x4012u, 0x08001047u, 4u, 0u, 0x00210001u, 0u,
	};
	static const uint32_t p_4012_b[] = {
		0x4012u, 0x08001050u, 36u, 0u,
		0x07fbe76du, 0x00000100u, 0x00007eb8u, 0x00000021u,
		0x0b439581u, 0x01eb851fu, 0x00008000u, 0x00008000u,
		0x08000000u, 0u,
	};
	static const uint32_t p_418e[] = {
		0x418eu, 0x0800103cu, 60u, 0u,
		7u, 3u, 0u, 5u, 0u, 7u, 0u, 9u, 0u, 11u, 0u, 13u, 0u, 15u, 0u, 0u,
	};
	static const uint32_t p_41bd_extra[] = {
		0x41bdu, 0x0800101fu, 4u, 0u, 0u, 0u,
		0x41bdu, 0x0800104du, 12u, 0u, 0u, 0u, 0u, 0u,
	};
	static const uint32_t p_41d2[] = {
		0x41d2u, 0x08001026u, 4u, 0u, 1u, 0u,
		0x41d2u, 0x08001031u, 12u, 0u, 0x1586u, 0x0d00u, 0u, 0u,
		0x41d2u, 0x08001313u, 4u, 0u, 0u, 0u,
	};
	/* SG 0xb0000045 (handset: 0x41df, 0x465b, 0x465c; CDDE+0x2f7c = 184 B) or SG 0xb0000043 (speaker: 0x41cd, 0x4246; CDDE+0x2f50 = 136 B) */
	uint32_t mod72 = on_speaker ? 0x41cdu : 0x41dfu;
	uint32_t mfc_iid = on_speaker ? GARNET_VOICE_RX_SPK_MFC_IID : GARNET_VOICE_RX_HS_MFC_IID;
	const uint32_t p_sg45[] = {
		mod72, 0x08001026u, 4u, 0u, 1u, 0u,
		mod72, 0x0800117fu, 4u, 0u, 1u, 0u,
		mfc_iid, 0x0800101fu, 4u, 0u, 0u, 0u,
		mfc_iid, 0x0800104du, 12u, 0u, on_speaker ? 0u : 1u, 0u, 0u, 0u,
	};

	(void)voice_gpr_set_cfg(src_port, AR_GPR_APM_IID, p_4012_a, sizeof(p_4012_a), "RX nonpersist 0x4012 basic");
	(void)voice_gpr_set_cfg(src_port, AR_GPR_APM_IID, p_4012_b, sizeof(p_4012_b), "RX nonpersist 0x4012 lim");
	(void)voice_gpr_set_cfg(src_port, AR_GPR_APM_IID, p_418e, sizeof(p_418e), "RX nonpersist 0x418e splt");
	(void)voice_gpr_set_cfg(src_port, AR_GPR_APM_IID, p_41bd_extra, sizeof(p_41bd_extra), "RX nonpersist 0x41bd extra");
	(void)voice_gpr_set_cfg(src_port, AR_GPR_APM_IID, p_41d2, sizeof(p_41d2), "RX nonpersist 0x41d2");
	(void)voice_gpr_set_cfg(src_port, AR_GPR_APM_IID, p_sg45, sizeof(p_sg45), "RX nonpersist 0x41df/mfc");
	if (!on_speaker) {
		static const uint32_t p_465c[] = {
			0x465cu, 0x08001026u, 4u, 0u, 1u, 0u,
			0x465cu, 0x08001031u, 12u, 0u, 0u, 0x465cu, 0u, 0u,
			0x465cu, 0x08001313u, 4u, 0u, 0u, 0u,
		};
		(void)voice_gpr_set_cfg(src_port, AR_GPR_APM_IID, p_465c, sizeof(p_465c), "RX nonpersist 0x465c");
	}
	if (fs19xx) {
		/* FS1945 SG 0xb0000002 (Mise_acdb_cal_fs.acdb CDDE+0xd0): MFC 0x40e9 converts 32b -> 16b before 0x4200 */
		static const uint32_t p_40e9[] = {
			0x40e9u, 0x0800101fu, 4u, 0u, 0u, 0u,
			0x40e9u, 0x08001024u, 8u, 0u, 96000u, 0xffff0010u,
			0x40e9u, 0x0800104du, 12u, 0u, 0u, 0u, 0u, 0u,
		};
		(void)voice_gpr_set_cfg(src_port, AR_GPR_APM_IID, p_40e9, sizeof(p_40e9), "RX nonpersist FS 0x40e9 16b");
	}
}

/*
 * Configure MUX_DEMUX 0x4006 (0x07001098) in RX Device SG 0xb0000002 (between 0x418e:1 and
 * 0x41d2:2 -> 0x4200:2). Without PARAM_ID_MUX_DEMUX_CONFIG (0x080011bd) + OUT_FORMAT (0x080011be),
 * 0x4006 has zero input->output channel connections and outputs 100% silence to TDM_SINK.
 * Both Mise_acdb_cal.acdb (POOL+0xf9eec) and Mise_acdb_cal_fs.acdb (POOL+0x115bc8) use the exact
 * same 112-byte 3-ch 32b/Q31 payload matching gpr-capture-20261229-154509 t=0.042s/69.943s/70.619s
 * (FS1945 converts 32b->16b downstream in MFC 0x40e9). Fall back to 2-ch 96 B if TDM_SINK uses 2 ch.
 */
static void
voice_cfg_rx_mux_demux(uint32_t src_port, uint16_t num_ch)
{
	if (num_ch == 3u) {
		static const uint32_t p_4006_3ch[] = {
			GARNET_VOICE_RX_MUX_DEMUX_IID, VOICE_PARAM_MUX_DEMUX_CFG, 52u, 0u,
			3u,                     /* num_of_connections = 3 (exact 154509 / Mise ACDB POOL+0xf9eec) */
			2u, 0u, 1u, 0u,         /* in_port=2, in_ch=0 -> out_port=1, out_ch=0 (FL -> AW 0x34 slot 0) */
			2u, 1u, 1u, 1u,         /* in_port=2, in_ch=1 -> out_port=1, out_ch=1 (FR -> AW 0x35 slot 1) */
			4u, 0u, 1u, 2u,         /* in_port=4, in_ch=0 -> out_port=1, out_ch=2 (slot 2, unconnected=0) */
			0u,                     /* 8-byte pad (68 -> 72 B) */
			GARNET_VOICE_RX_MUX_DEMUX_IID, VOICE_PARAM_MUX_DEMUX_OUT_FMT, 24u, 0u,
			1u,                     /* output_port_id = 1 */
			1u,                     /* data_format = 1 (DATA_FORMAT_FIXED_POINT) */
			0x001f0020u,            /* bit_width=32 (lo16), q_factor=31 (hi16) */
			3u,                     /* num_channels = 3 */
			0x00020001u,            /* ch_map[0]=1 (FL), ch_map[1]=2 (FR) */
			0x00000003u,            /* ch_map[2]=3 (FC), pad=0 (40 B; total 112 B) */
		};
		(void)voice_gpr_set_cfg(src_port, AR_GPR_APM_IID, p_4006_3ch, sizeof(p_4006_3ch),
		    "RX MUX_DEMUX 0x4006 3ch (112B)");
	} else {
		static const uint32_t p_4006_2ch[] = {
			GARNET_VOICE_RX_MUX_DEMUX_IID, VOICE_PARAM_MUX_DEMUX_CFG, 36u, 0u,
			2u,                     /* num_of_connections = 2 (FL, FR) */
			2u, 0u, 1u, 0u,         /* in_port=2, in_ch=0 -> out_port=1, out_ch=0 */
			2u, 1u, 1u, 1u,         /* in_port=2, in_ch=1 -> out_port=1, out_ch=1 */
			0u,                     /* 8-byte pad (52 -> 56 B) */
			GARNET_VOICE_RX_MUX_DEMUX_IID, VOICE_PARAM_MUX_DEMUX_OUT_FMT, 20u, 0u,
			1u,                     /* output_port_id = 1 */
			1u,                     /* data_format = 1 (DATA_FORMAT_FIXED_POINT) */
			0x001f0020u,            /* bit_width=32 (lo16), q_factor=31 (hi16) */
			2u,                     /* num_channels = 2 */
			0x00020001u,            /* ch_map[0]=1 (FL), ch_map[1]=2 (FR) */
			0u,                     /* 8-byte pad (36 -> 40 B; total 96 B) */
		};
		(void)voice_gpr_set_cfg(src_port, AR_GPR_APM_IID, p_4006_2ch, sizeof(p_4006_2ch),
		    "RX MUX_DEMUX 0x4006 2ch (96B)");
	}
}

static void
voice_cfg_tx_nonpersist_cal(uint32_t src_port, bool on_speaker)
{
	/* Exact Mise_acdb_cal.acdb TX device SG non-persistent cal:
	 *   Handset SG 0xb0000039 (CDDE+0x27d8 = 184 B, 154509 t=0.028s): 0x4147 + 0x4167 + 0x43af (1018/108a/1176)
	 *   Speaker SG 0xb0000003 (CDDE+0x0164 = 208 B):                 0x400a + 0x4168 + 0x43ad (1018/108a/1176) */
	uint32_t log_iid = on_speaker ? 0x400au : 0x4147u;
	uint32_t log_code = on_speaker ? 0x0e01u : 0x0e03u;
	uint32_t splt_iid = on_speaker ? GARNET_VTX_SPK_SPLT_IID : GARNET_VTX_HS_SPLT_IID;
	uint32_t dma_iid = on_speaker ? GARNET_VOICE_TX_SPK_DMA_IID : GARNET_VOICE_TX_HS_DMA_IID;
	const uint32_t p_log[] = {
		log_iid, 0x08001026u, 4u, 0u, 1u, 0u,
		log_iid, 0x08001031u, 12u, 0u, 0x1586u, log_code, 0u, 0u,
	};
	const uint32_t p_tx[] = {
		splt_iid, 0x0800103cu, 4u, 0u, 0u, 0u,
		dma_iid, VOICE_PARAM_HW_EP_FS_FACTOR, 4u, 0u, 1u, 0u,
		dma_iid, 0x0800108au, 2u, 0u, 0u, 0u,
		dma_iid, VOICE_PARAM_HW_EP_POWER_MODE, 4u, 0u, 0u, 0u,
	};

	(void)voice_gpr_set_cfg(src_port, AR_GPR_APM_IID, p_log, sizeof(p_log), "TX nonpersist log");
	if (on_speaker) {
		static const uint32_t p_400a_rsv[] = { 0x400au, 0x08001313u, 4u, 0u, 0u, 0u };
		(void)voice_gpr_set_cfg(src_port, AR_GPR_APM_IID, p_400a_rsv, sizeof(p_400a_rsv), "TX nonpersist 0x400a rsv");
	}
	(void)voice_gpr_set_cfg(src_port, AR_GPR_APM_IID, p_tx, sizeof(p_tx), "TX nonpersist splt+dma");
}

static void
voice_set_unity_gains(bool on_speaker, bool tx_open, bool aw_dsp_kept)
{
	uint32_t rx_gain_iid = on_speaker ? GARNET_VOICE_RX_SPK_GAIN_IID : GARNET_VOICE_RX_HS_GAIN_IID;
	uint32_t pop_supp_iid = on_speaker ? GARNET_VOICE_RX_SPK_POP_SUPP_IID : GARNET_VOICE_RX_HS_POP_SUPP_IID;
	const uint32_t rx_gain[] = { rx_gain_iid, VOICE_PARAM_GAIN, 4u, 0u, VOICE_GAIN_UNITY_Q13, 0u };
	const uint32_t rx_pop[]  = { pop_supp_iid, VOICE_PARAM_POP_SUPP_MUTE, 4u, 0u, 0u, 0u };
	const uint32_t tx_g1[]   = { GARNET_VOICE_TX_GAIN1_IID, VOICE_PARAM_GAIN, 4u, 0u, VOICE_GAIN_UNITY_Q13, 0u };
	const uint32_t tx_g2[]   = { GARNET_VOICE_TX_GAIN2_IID, VOICE_PARAM_GAIN, 4u, 0u, VOICE_GAIN_UNITY_Q13, 0u };

	/* Leave 0x421f (0x07001018) PID 0x08001033 at garnet_vcal_rx_40's 0xffffffff:
	 * boot log 104842 proved Q13 0x2000 fails with status 0x2 (bad parameter) and GET_CFG reads 0xffffffff. */
	(void)voice_gpr_set_cfg(VOICE_RX_GPR_PORT, AR_GPR_APM_IID, rx_gain, sizeof(rx_gain), "RX GAIN unity 0dB");
	(void)voice_gpr_set_cfg(VOICE_RX_GPR_PORT, AR_GPR_APM_IID, rx_pop, sizeof(rx_pop), "RX POP_SUPP unmute");
	if (aw_dsp_kept) {
		/* Matches 154509 t=0.150s: send profile=0 directly to 0x42d3 instead of disabling it. */
		const uint32_t aw_prof[] = { GARNET_VOICE_RX_AW_DSP_IID, VOICE_PARAM_AW_DSP_PROFILE, 4u, 0u, 0u, 0u };
		(void)voice_gpr_set_cfg(VOICE_RX_GPR_PORT, GARNET_VOICE_RX_AW_DSP_IID, aw_prof, sizeof(aw_prof),
		    "RX Awinic DSP 0x42d3 profile=0");
	}
	if (tx_open) {
		(void)voice_gpr_set_cfg(VOICE_TX_GPR_PORT, AR_GPR_APM_IID, tx_g1, sizeof(tx_g1), "TX GAIN 0x455e unity 0dB");
		(void)voice_gpr_set_cfg(VOICE_TX_GPR_PORT, AR_GPR_APM_IID, tx_g2, sizeof(tx_g2), "TX GAIN 0x41aa unity 0dB");
	}
}

static void
voice_log_telemetry(const char *tag, bool on_speaker, bool graph_on_speaker, bool tx_started)
{
	uint32_t rx_gain_iid = graph_on_speaker ? GARNET_VOICE_RX_SPK_GAIN_IID : GARNET_VOICE_RX_HS_GAIN_IID;
	uint32_t pop_supp_iid = graph_on_speaker ? GARNET_VOICE_RX_SPK_POP_SUPP_IID : GARNET_VOICE_RX_HS_POP_SUPP_IID;
	uint32_t tx_dma_iid = graph_on_speaker ? GARNET_VOICE_TX_SPK_DMA_IID : GARNET_VOICE_TX_HS_DMA_IID;

	say("voice: --- TELEMETRY [%s] (VSID=%#x route=%s graph=%s tx=%d) ---\n",
	    tag, voice_active_vsid, on_speaker ? "SPEAKERPHONE" : "EARPIECE",
	    graph_on_speaker ? "SPK" : "HS", tx_started ? 1 : 0);
	voice_gpr_get_cfg(VOICE_RX_GPR_PORT, AR_GPR_APM_IID, GARNET_VOICE_TDM_SINK_IID, VOICE_PARAM_HW_EP_MF_CFG, 12u, "RX_TDM_MF");
	voice_gpr_get_cfg(VOICE_RX_GPR_PORT, AR_GPR_APM_IID, GARNET_VOICE_TDM_SINK_IID, VOICE_PARAM_TDM_INTF_CFG, 28u, "RX_TDM_INTF");
	voice_gpr_get_cfg(VOICE_RX_GPR_PORT, AR_GPR_APM_IID, GARNET_VOICE_TDM_SINK_IID, VOICE_PARAM_TDM_LANE_CFG, 4u, "RX_TDM_LANE");
	voice_gpr_get_cfg(VOICE_RX_GPR_PORT, AR_GPR_APM_IID, GARNET_VOICE_TDM_SINK_IID, VOICE_PARAM_HW_EP_FS_FACTOR, 4u, "RX_TDM_FS");
	voice_gpr_get_cfg(VOICE_RX_GPR_PORT, AR_GPR_APM_IID, GARNET_VOICE_TDM_SINK_IID, VOICE_PARAM_HW_EP_CLK_ATTR, 16u, "RX_TDM_CLK");
	voice_gpr_get_cfg(VOICE_RX_GPR_PORT, AR_GPR_APM_IID, GARNET_VOICE_RX_MUX_DEMUX_IID, VOICE_PARAM_MUX_DEMUX_CFG, 52u, "RX_MUX_CFG");
	voice_gpr_get_cfg(VOICE_RX_GPR_PORT, AR_GPR_APM_IID, GARNET_VOICE_RX_MUX_DEMUX_IID, VOICE_PARAM_MUX_DEMUX_OUT_FMT, 24u, "RX_MUX_FMT");
	voice_gpr_get_cfg(VOICE_RX_GPR_PORT, AR_GPR_APM_IID, 0x41d2u, VOICE_PARAM_MODULE_ENABLE, 4u, "RX_41D2_EN");
	voice_gpr_get_cfg(VOICE_RX_GPR_PORT, AR_GPR_APM_IID, 0x4012u, VOICE_PARAM_MODULE_ENABLE, 4u, "RX_4012_EN");
	voice_gpr_get_cfg(VOICE_RX_GPR_PORT, AR_GPR_APM_IID, GARNET_VOICE_RX_SPLT_DEV_IID, 0x0800103cu, 60u, "RX_418E_CFG");
	if (!graph_on_speaker) {
		voice_gpr_get_cfg(VOICE_RX_GPR_PORT, AR_GPR_APM_IID, 0x465cu, VOICE_PARAM_MODULE_ENABLE, 4u, "RX_465C_EN");
	}
	voice_gpr_get_cfg(VOICE_RX_GPR_PORT, AR_GPR_APM_IID, GARNET_VOICE_RX_MFC_DEV_IID, VOICE_PARAM_MFC_OUT_MEDIA_FMT, 12u, "RX_MFC_DEV");
	voice_gpr_get_cfg(VOICE_RX_GPR_PORT, AR_GPR_APM_IID,
	    graph_on_speaker ? GARNET_VOICE_RX_SPK_MFC_IID : GARNET_VOICE_RX_HS_MFC_IID,
	    VOICE_PARAM_MFC_OUT_MEDIA_FMT, 12u, "RX_MFC1_MF");
	voice_gpr_get_cfg(VOICE_RX_GPR_PORT, AR_GPR_APM_IID,
	    graph_on_speaker ? GARNET_VOICE_RX_SPK_MFC2_IID : GARNET_VOICE_RX_HS_MFC2_IID,
	    VOICE_PARAM_MFC_OUT_MEDIA_FMT, 12u, "RX_MFC2_MF");
	voice_gpr_get_cfg(VOICE_RX_GPR_PORT, AR_GPR_APM_IID, rx_gain_iid, VOICE_PARAM_GAIN, 4u, "RX_GAIN");
	voice_gpr_get_cfg(VOICE_RX_GPR_PORT, AR_GPR_APM_IID, GARNET_VOICE_RX_VOL_CTRL_IID, VOICE_PARAM_VOL_CTRL_MASTER_GAIN, 4u, "RX_VOL");
	voice_gpr_get_cfg(VOICE_RX_GPR_PORT, AR_GPR_APM_IID, pop_supp_iid, VOICE_PARAM_POP_SUPP_MUTE, 4u, "RX_POP");
	voice_gpr_get_cfg(VOICE_RX_GPR_PORT, AR_GPR_APM_IID, GARNET_VOICE_RX_DEC_IID, VOICE_PARAM_MODULE_ENABLE, 4u, "RX_DEC_EN");
	if (!graph_on_speaker) {
		voice_gpr_get_cfg(VOICE_RX_GPR_PORT, AR_GPR_APM_IID, GARNET_VOICE_RX_HS_VEND_IID, VOICE_PARAM_MODULE_ENABLE, 4u, "RX_VEND_EN");
	}
	voice_gpr_get_cfg(VOICE_RX_GPR_PORT, GARNET_VOICE_VCPM_IID, GARNET_VOICE_VCPM_IID, VOICE_PARAM_VCPM_VSID_MAP, 8u, "VCPM_VSID");
	voice_gpr_get_cfg(VOICE_RX_GPR_PORT, GARNET_VOICE_VCPM_IID, GARNET_VOICE_VCPM_IID, VOICE_PARAM_VCPM_SESSION, 32u, "VCPM_KEYS");
	if (tx_started) {
		voice_gpr_get_cfg(VOICE_TX_GPR_PORT, AR_GPR_APM_IID, tx_dma_iid, VOICE_PARAM_HW_EP_MF_CFG, 12u, "TX_DMA_MF");
		voice_gpr_get_cfg(VOICE_TX_GPR_PORT, AR_GPR_APM_IID, tx_dma_iid, VOICE_PARAM_CODEC_DMA_INTF_CFG, 12u, "TX_DMA_INTF");
		voice_gpr_get_cfg(VOICE_TX_GPR_PORT, AR_GPR_APM_IID, tx_dma_iid, VOICE_PARAM_HW_EP_FS_FACTOR, 4u, "TX_DMA_FS");
		voice_gpr_get_cfg(VOICE_TX_GPR_PORT, AR_GPR_APM_IID, GARNET_VOICE_TX_GAIN1_IID, VOICE_PARAM_GAIN, 4u, "TX_GAIN1");
		voice_gpr_get_cfg(VOICE_TX_GPR_PORT, AR_GPR_APM_IID, GARNET_VOICE_TX_GAIN2_IID, VOICE_PARAM_GAIN, 4u, "TX_GAIN2");
		voice_gpr_get_cfg(VOICE_TX_GPR_PORT, AR_GPR_APM_IID, GARNET_VOICE_TX_MFC_IID, VOICE_PARAM_MFC_OUT_MEDIA_FMT, 12u, "TX_MFC_MF");
		voice_gpr_get_cfg(VOICE_TX_GPR_PORT, AR_GPR_APM_IID, GARNET_VOICE_TX_ENC_IID, VOICE_PARAM_MODULE_ENABLE, 4u, "TX_ENC_EN");
		if (!graph_on_speaker) {
			voice_gpr_get_cfg(VOICE_TX_GPR_PORT, AR_GPR_APM_IID, GARNET_VOICE_TX_B1_MFC_IID, VOICE_PARAM_MFC_OUT_MEDIA_FMT, 12u, "TX_B1_MFC");
			voice_gpr_get_cfg(VOICE_TX_GPR_PORT, AR_GPR_APM_IID, GARNET_VOICE_TX_B1_GAIN_IID, VOICE_PARAM_GAIN, 4u, "TX_B1_GAIN");
		}
	}
	hakios_adsp_gpr_stats(tag);
	hakios_adsp_qrtr_bridge_stats(tag);
	hakios_mpss_qrtr_bridge_stats(tag);
	hakios_adsp_smem_cross_dsp_telemetry(tag);
	hakios_sound_voice_telemetry(tag);
	hakios_speaker_voice_telemetry(tag);
	hakios_mic_voice_telemetry(tag);
}

static bool
voice_cfg_rx_tdm_android(uint32_t src_port, bool fs19xx, uint32_t intf_idx, uint16_t num_ch,
    uint32_t slot_mask, uint16_t sync_mode, bool with_clk_attr)
{
	uint32_t rate = voice_rx_rate_arg ? voice_rx_rate_arg : 96000u;
	uint16_t slot_bits = fs19xx ? 16u : 32u;
	uint32_t lpaif = hakios_board()->speaker.sound_lpaif ? hakios_board()->speaker.sound_lpaif : 3u;
	/* Matches BOTH gpr-capture-20261229-154509 t=0.006s (17144 B OOB cal: Mise ACDB CDDE+0x13c)
	 * AND t=0.045s/0.046s verbatim:
	 *   - dst=0x1:  FS_FACTOR (0x08001018=1), TDM_LANE_CFG (0x0800106A=2, physical lane 1 = lpi-gpio9!),
	 *               and optionally HW_EP_CLK_ATTR (0x0800113C={0,0,4,0}).
	 *   - dst=0x4200: HW_EP_MF_CFG (96kHz/32b/3ch) + TDM_INTF_CFG (mask=0x7, nslots=4, sync=0 SHORT_SYNC, delay=1).
	 * CRITICAL: pre-49/pre-50 omitted 0x0800106A=2 (lane 1), which sound.c sets (align=2)! */
	static const uint32_t p_acdb_lane_fs[] = {
		GARNET_VOICE_TDM_SINK_IID, VOICE_PARAM_HW_EP_FS_FACTOR, 4u, 0u, 1u, 0u,
		GARNET_VOICE_TDM_SINK_IID, VOICE_PARAM_TDM_LANE_CFG, 4u, 0u, 2u, 0u,
	};
	static const uint32_t p_acdb_clk[] = {
		GARNET_VOICE_TDM_SINK_IID, VOICE_PARAM_HW_EP_CLK_ATTR, 16u, 0u, 0u, 0u, 4u, 0u,
	};
	struct {
		struct ar_param_data p_mf;
		uint32_t sample_rate;
		uint16_t bit_width, num_channels;
		uint32_t data_format;
		uint32_t pad_mf;
	} __attribute__((packed)) mf;
	struct {
		struct ar_param_data p_intf;
		struct ar_tdm_intf_cfg tdm;
		uint32_t pad_intf;
	} __attribute__((packed)) intf;
	char label[80];

	if (!voice_gpr_set_cfg(src_port, AR_GPR_APM_IID, p_acdb_lane_fs, sizeof(p_acdb_lane_fs),
	    "RX TDM_SINK 0x4200 FS=1 LANE=2")) {
		return false;
	}
	if (with_clk_attr) {
		(void)voice_gpr_set_cfg(src_port, AR_GPR_APM_IID, p_acdb_clk, sizeof(p_acdb_clk),
		    "RX TDM_SINK 0x4200 CLK_ATTR=4");
	}

	uint32_t tdm_dst = voice_tdm_dst_apm ? AR_GPR_APM_IID : GARNET_VOICE_TDM_SINK_IID;
	bzero(&mf, sizeof(mf));
	mf.p_mf = (struct ar_param_data){ GARNET_VOICE_TDM_SINK_IID, VOICE_PARAM_HW_EP_MF_CFG, 12u, 0u };
	mf.sample_rate = rate;
	mf.bit_width = slot_bits;
	mf.num_channels = num_ch;
	mf.data_format = 1u;            /* interleaved */
	snprintf(label, sizeof(label), "RX TDM_SINK 0x4200 MF %uHz/%ub/%uch", rate, slot_bits, num_ch);
	if (!voice_gpr_set_cfg(src_port, tdm_dst, &mf, 16u + 12u, label)) {
		return false;
	}

	bzero(&intf, sizeof(intf));
	intf.p_intf = (struct ar_param_data){ GARNET_VOICE_TDM_SINK_IID, VOICE_PARAM_TDM_INTF_CFG, sizeof(intf.tdm), 0u };
	intf.tdm.lpaif_type = lpaif;
	intf.tdm.intf_idx = intf_idx;
	intf.tdm.sync_src = 1u;         /* INTERNAL */
	intf.tdm.ctrl_data_oe = 1u;
	intf.tdm.slot_mask = slot_mask; /* 0x7 = slots 0+1+2 (Android 154509) */
	intf.tdm.nslots = 4u;           /* 4x32x96k=12.288M (AW) or 4x16x96k=6.144M (FS1945) */
	intf.tdm.slot_width = slot_bits;
	intf.tdm.sync_mode = sync_mode; /* 0 = SHORT_SYNC (Android 154509), 1 = LONG_SYNC (sound.c) */
	intf.tdm.sync_invert = 0u;
	intf.tdm.sync_data_delay = 1u;
	snprintf(label, sizeof(label), "RX TDM_SINK 0x4200 INTF intf=%u mask=%#x sync=%u clk=%u",
	    intf_idx, slot_mask, sync_mode, with_clk_attr ? 1u : 0u);
	return voice_gpr_set_cfg(src_port, tdm_dst, &intf, 16u + sizeof(intf.tdm), label);
}

static bool
voice_cfg_rx_tdm_ex(uint32_t src_port, bool fs19xx, uint32_t intf_idx, uint16_t sync_mode, bool with_clk_attr)
{
	uint32_t rate = voice_rx_rate_arg ? voice_rx_rate_arg : 96000u;
	uint16_t slot_bits = fs19xx ? 16u : 32u;
	uint32_t lpaif = hakios_board()->speaker.sound_lpaif ? hakios_board()->speaker.sound_lpaif : 3u;
	/* Matches proven Garnet sound.c TDM_SINK configuration sent to AR_GPR_APM_IID (0x1).
	 * On Garnet silicon, AR_APM_PARAM_HW_EP_CLK_ATTR (0x0800113C) passes SET_CFG but fails
	 * GRAPH_START (status 0x1), so it is omitted on the primary attempt. */
	struct {
		struct ar_param_data p_intf;
		struct ar_tdm_intf_cfg tdm;
		uint32_t pad_intf;
		struct ar_param_data p_mf;
		uint32_t sample_rate;
		uint16_t bit_width, num_channels;
		uint32_t data_format;
		uint32_t pad_mf;
		struct ar_param_data p_fs;
		uint32_t frame_size_factor;
		uint32_t pad_fs;
		struct ar_param_data p_lane;
		uint16_t lane_mask, lane_rsv;
		uint32_t pad_lane;
		struct ar_param_data p_clk;
		uint32_t clk_attr[4];
	} __attribute__((packed)) cfg;
	uint32_t send_len = with_clk_attr ? (uint32_t)sizeof(cfg) :
	    (uint32_t)(sizeof(cfg) - sizeof(cfg.p_clk) - sizeof(cfg.clk_attr));
	char label[64];

	bzero(&cfg, sizeof(cfg));
	cfg.p_intf = (struct ar_param_data){ GARNET_VOICE_TDM_SINK_IID, VOICE_PARAM_TDM_INTF_CFG, sizeof(cfg.tdm), 0u };
	cfg.tdm.lpaif_type = lpaif;
	cfg.tdm.intf_idx = intf_idx;
	cfg.tdm.sync_src = 1u;          /* INTERNAL */
	cfg.tdm.ctrl_data_oe = 1u;
	cfg.tdm.slot_mask = 3u;         /* slots 0+1 matching 2-ch MF (0x35 is muted/off in earpiece mode) */
	cfg.tdm.nslots = 4u;            /* 4x32x96k=12.288M (AW) or 4x16x96k=6.144M (FS1945) */
	cfg.tdm.slot_width = slot_bits;
	cfg.tdm.sync_mode = sync_mode;  /* 1 = LONG_SYNC (verified on Garnet sound.c), 0 = SHORT_SYNC */
	cfg.tdm.sync_invert = 0u;
	cfg.tdm.sync_data_delay = 1u;
	cfg.p_mf = (struct ar_param_data){ GARNET_VOICE_TDM_SINK_IID, VOICE_PARAM_HW_EP_MF_CFG, 12u, 0u };
	cfg.sample_rate = rate;
	cfg.bit_width = slot_bits;
	cfg.num_channels = 2u;
	cfg.data_format = 1u;           /* interleaved */
	cfg.p_fs = (struct ar_param_data){ GARNET_VOICE_TDM_SINK_IID, VOICE_PARAM_HW_EP_FS_FACTOR, 4u, 0u };
	cfg.frame_size_factor = 1u;
	cfg.p_lane = (struct ar_param_data){ GARNET_VOICE_TDM_SINK_IID, VOICE_PARAM_TDM_LANE_CFG, 4u, 0u };
	cfg.lane_mask = 2u;             /* physical lane 1 */
	if (with_clk_attr) {
		cfg.p_clk = (struct ar_param_data){ GARNET_VOICE_TDM_SINK_IID, VOICE_PARAM_HW_EP_CLK_ATTR, 16u, 0u };
		cfg.clk_attr[2] = 4u;
	}

	snprintf(label, sizeof(label), "RX TDM_SINK 0x4200 intf=%u sync=%u clk=%u",
	    intf_idx, sync_mode, with_clk_attr ? 1u : 0u);
	return voice_gpr_set_cfg(src_port, AR_GPR_APM_IID, &cfg, send_len, label);
}

static bool
voice_diag_start_sgs(uint32_t src_port, const uint32_t *sgs, uint32_t n_sg, const char *prefix)
{
	uint32_t started_sgs[8];
	uint32_t n_started = 0;
	bool all_ok = true;

	for (uint32_t i = 0; i < n_sg && i < 8u; i++) {
		char label[48];
		snprintf(label, sizeof(label), "%s_DIAG_START %#x", prefix, sgs[i]);
		if (voice_gpr_graph_mgmt(src_port, AR_APM_CMD_GRAPH_START, &sgs[i], 1u, label)) {
			started_sgs[n_started++] = sgs[i];
		} else {
			all_ok = false;
		}
	}
	if (!all_ok && n_started > 0) {
		(void)voice_gpr_graph_mgmt(src_port, AR_APM_CMD_GRAPH_STOP, started_sgs, n_started, "DIAG stop partial");
	}
	return all_ok;
}

static void
voice_cfg_rx_mfc(uint32_t src_port, bool speakerphone)
{
	/* Matches gpr-capture-20261229-154509 t=0.039s verbatim:
	 * single bundled SET_CFG to dst=0x1 setting the two 48kHz routing/PP MFCs
	 * (0x465b + 0x41dd for handset; 0x4246 + 0x41cb for speaker) to 48000 Hz, 32-bit,
	 * 2-ch, fmt=1, ch_map={1,2} (0x00020001). Then explicitly set device MFC 0x41bd to
	 * 96 kHz (voice_rx_rate_arg fallback): in Android 154509, 0x41bd's 0x08001024 lives
	 * in the 17144 B OOB non-persistent cal blob (t=0.006s, CDDE+0x104) which voice.c
	 * omits, and 0x41bd is the only MFC between 0x4012 (48 kHz) and TDM_SINK (96 kHz). */
	uint32_t mfc1 = speakerphone ? GARNET_VOICE_RX_SPK_MFC_IID : GARNET_VOICE_RX_HS_MFC_IID;
	uint32_t mfc2 = speakerphone ? GARNET_VOICE_RX_SPK_MFC2_IID : GARNET_VOICE_RX_HS_MFC2_IID;
	uint32_t dev_rate = voice_rx_rate_arg ? voice_rx_rate_arg : 96000u;
	const uint32_t p[] = {
		mfc1, VOICE_PARAM_MFC_OUT_MEDIA_FMT, 12u, 0u,
		48000u, 0x00020020u, 0x00020001u, 0u,
		mfc2, VOICE_PARAM_MFC_OUT_MEDIA_FMT, 12u, 0u,
		48000u, 0x00020020u, 0x00020001u, 0u,
	};
	const uint32_t p_dev[] = {
		GARNET_VOICE_RX_MFC_DEV_IID, VOICE_PARAM_MFC_OUT_MEDIA_FMT, 8u, 0u,
		dev_rate, 0xffff0020u,  /* exact Mise_acdb_cal.acdb POOL+0xdcfc4: 96kHz, 32-bit, keep input ch */
	};

	(void)voice_gpr_set_cfg(src_port, AR_GPR_APM_IID, p, sizeof(p), "RX MFC 48kHz/32b/2ch (pair)");
	(void)voice_gpr_set_cfg(src_port, AR_GPR_APM_IID, p_dev, sizeof(p_dev), "RX MFC 0x41bd 96kHz/32b/2ch");
}

static bool
voice_cfg_tx_dma(uint32_t src_port, bool speakerphone)
{
	uint32_t dma_iid = speakerphone ? GARNET_VOICE_TX_SPK_DMA_IID : GARNET_VOICE_TX_HS_DMA_IID;
	uint16_t num_ch = (voice_tx_ch == 2u) ? 2u : 1u;
	uint32_t ch_mask = (voice_tx_ch == 2u) ? 0xcu : (1u << 1); /* 0xc=DEC2+DEC3 (154509), 0x2=DEC1 (mic.c) */
	/* Matches gpr-capture-20261229-154509 t=0.112s/0.113s verbatim:
	 * two separate SET_CFGs sent directly to dst=0x43af (sz=12 each), NO FS_FACTOR, NO POWER_MODE.
	 * Note: Android uses 2-ch DEC2+DEC3 (0xc); default stays 1-ch DEC1 (0x2) to match mic.c until
	 * mic.c enables DEC2+DEC3 (override with boot-arg voice_tx_ch=2). */
	struct {
		struct ar_param_data p_mf;
		uint32_t sample_rate;
		uint16_t bit_width, num_channels;
		uint32_t data_format;
		uint32_t pad_mf;
	} __attribute__((packed)) mf;
	struct {
		struct ar_param_data p_intf;
		uint32_t lpaif_type, intf_idx, ch_mask;
		uint32_t pad_intf;
	} __attribute__((packed)) intf;
	char label[64];

	bzero(&mf, sizeof(mf));
	mf.p_mf = (struct ar_param_data){ dma_iid, VOICE_PARAM_HW_EP_MF_CFG, 12u, 0u };
	mf.sample_rate = 48000u;
	mf.bit_width = 16u;
	mf.num_channels = num_ch;
	mf.data_format = 1u;            /* interleaved */
	snprintf(label, sizeof(label), "TX CODEC_DMA %#x MF 48kHz/16b/%uch", dma_iid, num_ch);
	if (!voice_gpr_set_cfg(src_port, dma_iid, &mf, 16u + 12u, label)) {
		return false;
	}

	bzero(&intf, sizeof(intf));
	intf.p_intf = (struct ar_param_data){ dma_iid, VOICE_PARAM_CODEC_DMA_INTF_CFG, 12u, 0u };
	intf.lpaif_type = 1u;           /* LPAIF_RXTX (Garnet resourcemanager_parrot_qrd.xml) */
	intf.intf_idx = 4u;             /* TX_CODEC_DMA_TX_3 */
	intf.ch_mask = ch_mask;
	snprintf(label, sizeof(label), "TX CODEC_DMA %#x INTF mask=%#x", dma_iid, ch_mask);
	return voice_gpr_set_cfg(src_port, dma_iid, &intf, 16u + 12u, label);
}

struct voice_vcal_entry {
	uint32_t src_port;
	uint32_t sg;
	uint32_t offset;
	uint32_t size;
	bool registered;
};

static bool
voice_vcal_register_one(uint32_t src_port, const struct voice_oob_buf *oob, uint32_t sg,
    const uint8_t *blob, uint32_t size, uint32_t *cursor, const char *dir, struct voice_vcal_entry *out)
{
	struct ar_cmd_header hdr;
	struct hakios_apr_answer ans;
	uint32_t off = *cursor;
	uint32_t aligned = AR_ALIGN8(size);

	bzero(out, sizeof(*out));
	if (!oob->mapped || oob->mem == 0 || size == 0 || off + aligned > oob->bytes) {
		say("voice: VCAL REGISTER %s %#x: OOB space exhausted (off=%#x sz=%u avail=%u)\n",
		    dir, sg, off, size, oob->bytes);
		return false;
	}
	memcpy((void *)(oob->mem + off), blob, size);
	hakios_cache_clean(oob->mem + off, oob->mem + off + aligned);
	bzero(&hdr, sizeof(hdr));
	hdr.addr_lsw = (uint32_t)(oob->dsp_addr + off);
	hdr.addr_msw = (uint32_t)((oob->dsp_addr + off) >> 32);
	hdr.mem_map_handle = oob->map_handle;
	hdr.payload_size = size;
	bzero(&ans, sizeof(ans));
	if (!hakios_adsp_gpr(src_port, AR_GPR_APM_IID, 0, VOICE_APM_CMD_REGISTER_CFG, &hdr, (uint32_t)sizeof(hdr), 5000, &ans)) {
		say("voice: VCAL REGISTER %s %#x (%u B @ +%#x): NO ANSWER\n", dir, sg, size, off);
		return false;
	}
	if (ans.opcode != AR_GPR_BASIC_RSP_RESULT || ans.length < 8) {
		say("voice: VCAL REGISTER %s %#x (%u B @ +%#x): unexpected opcode %#x len %u\n",
		    dir, sg, size, off, ans.opcode, ans.length);
		return false;
	}
	say("voice: VCAL REGISTER %s %#x (%u B @ +%#x): %s (status %#x: %s)\n", dir, sg, size, off,
	    ans.words[1] == 0 ? "OK" : "REFUSED", ans.words[1], hakios_apr_status_name(ans.words[1]));
	if (ans.words[1] != 0) {
		return false;
	}
	*cursor = off + aligned;
	out->src_port = src_port;
	out->sg = sg;
	out->offset = off;
	out->size = size;
	out->registered = true;
	return true;
}

static void
voice_vcal_deregister(const struct voice_oob_buf *oob, struct voice_vcal_entry *e, const char *dir)
{
	struct ar_cmd_header hdr;
	struct hakios_apr_answer ans;

	if (!e->registered || !oob->mapped) {
		return;
	}
	bzero(&hdr, sizeof(hdr));
	hdr.addr_lsw = (uint32_t)(oob->dsp_addr + e->offset);
	hdr.addr_msw = (uint32_t)((oob->dsp_addr + e->offset) >> 32);
	hdr.mem_map_handle = oob->map_handle;
	hdr.payload_size = e->size;
	bzero(&ans, sizeof(ans));
	if (hakios_adsp_gpr(e->src_port, AR_GPR_APM_IID, 0, VOICE_APM_CMD_DEREGISTER_CFG, &hdr, (uint32_t)sizeof(hdr), 2000, &ans) &&
	    ans.opcode == AR_GPR_BASIC_RSP_RESULT && ans.length >= 8) {
		say("voice: VCAL deregister %s %#x: %s (status %#x: %s)\n", dir, e->sg,
		    ans.words[1] == 0 ? "OK" : "REFUSED", ans.words[1], hakios_apr_status_name(ans.words[1]));
	} else {
		say("voice: VCAL deregister %s %#x: NO ANSWER\n", dir, e->sg);
	}
	e->registered = false;
}

static void
voice_run_session(void)
{
	const struct hakios_board *b = hakios_board();
	bool fs19xx = hakios_speaker_is_fs19xx();
	bool on_speaker = voice_speaker_want;
	uint32_t clk_id = b->speaker.sound_clock_id ? b->speaker.sound_clock_id : VOICE_TDM_CLK_ID_DEFAULT;
	uint32_t tdm_hz = fs19xx ? 6144000u : 12288000u;
	bool lpass_core = false, tdm_clk = false, tdm_pins = false, tx_hw_up = false;
	bool rx_open = false, tx_open = false, rx_started = false, tx_started = false, amp_up = false;
	struct voice_oob_buf oob;
	struct voice_vcal_entry vcal_rx[3];
	struct voice_vcal_entry vcal_tx[2];
	uint32_t vcal_cursor = VOICE_OOB_VCAL_OFFSET;
	const uint8_t *rx_blob, *tx_blob;
	uint32_t rx_blob_sz, tx_blob_sz;
	const uint32_t *rx_sgs, *tx_sgs;
	uint32_t rx_n_sg, tx_n_sg;
	uint32_t active_tx_sgs[4];
	uint32_t active_tx_n_sg = 0;
	uint64_t began = now_us();

	bzero(&oob, sizeof(oob));
	bzero(vcal_rx, sizeof(vcal_rx));
	bzero(vcal_tx, sizeof(vcal_tx));
	voice_active_vsid = voice_wanted_vsid;
	say("voice: START call audio (VSID %#x, route=%s, amp=%s)\n",
	    voice_active_vsid, on_speaker ? "SPEAKERPHONE" : "EARPIECE", fs19xx ? "FS1945" : "AW88261");

	/* Yield Darwin playback and capture so voice graphs exclusively own TDM_SINK / WCD937x / amps. */
	hakios_sound_voice_hold(true);
	hakios_mic_voice_hold(true);

	/* Select Garnet ACDBv3 graph blobs for this hardware family and route. */
	if (on_speaker) {
		rx_blob = fs19xx ? garnet_vrx_speaker_fs_open : garnet_vrx_speaker_aw_open;
		rx_blob_sz = fs19xx ? sizeof(garnet_vrx_speaker_fs_open) : sizeof(garnet_vrx_speaker_aw_open);
		rx_sgs = fs19xx ? garnet_vrx_speaker_fs_sgs : garnet_vrx_speaker_aw_sgs;
		rx_n_sg = (uint32_t)(sizeof(garnet_vrx_speaker_aw_sgs) / sizeof(uint32_t));
		tx_blob = garnet_vtx_speaker_open;
		tx_blob_sz = sizeof(garnet_vtx_speaker_open);
		tx_sgs = garnet_vtx_speaker_sgs;
		tx_n_sg = (uint32_t)(sizeof(garnet_vtx_speaker_sgs) / sizeof(uint32_t));
	} else {
		rx_blob = fs19xx ? garnet_vrx_handset_fs_open : garnet_vrx_handset_aw_open;
		rx_blob_sz = fs19xx ? sizeof(garnet_vrx_handset_fs_open) : sizeof(garnet_vrx_handset_aw_open);
		rx_sgs = fs19xx ? garnet_vrx_handset_fs_sgs : garnet_vrx_handset_aw_sgs;
		rx_n_sg = (uint32_t)(sizeof(garnet_vrx_handset_aw_sgs) / sizeof(uint32_t));
		tx_blob = garnet_vtx_handset_open;
		tx_blob_sz = sizeof(garnet_vtx_handset_open);
		tx_sgs = garnet_vtx_handset_sgs;
		tx_n_sg = (uint32_t)(sizeof(garnet_vtx_handset_sgs) / sizeof(uint32_t));
	}

	lpass_core = ar_prm_hw_core(VOICE_GPR_PORT, AR_PRM_HW_CORE_LPASS, true);
	tdm_clk = ar_prm_clock(VOICE_GPR_PORT, clk_id, tdm_hz);
	if (tdm_clk) {
		hakios_sound_voice_pins(true);
		tdm_pins = true;
	}
	/* Bring up WCD937x + 19.2 MHz TX/VA PRM clocks + SoundWire TX (swr2) + LPASS TX macro DEC1. */
	tx_hw_up = hakios_mic_voice_hw(true);
	say("voice: HW lpass=%d tdm_clk(0x%x,%u)=%d tdm_pins=%d tx_hw=%d\n",
	    lpass_core, clk_id, tdm_hz, tdm_clk, tdm_pins, tx_hw_up);

	(void)hakios_speaker_voice_route(true, on_speaker);

	if (!voice_oob_acquire(&oob)) {
		goto down;
	}

	bool graph_on_speaker = on_speaker;
	bool aw_dsp_kept = false;
	if (!fs19xx && voice_rx_bypass_aw) {
		uint32_t rx_flen = voice_bypass_rx_aw_dsp(rx_blob, rx_blob_sz, voice_rx_flt_buf, sizeof(voice_rx_flt_buf));
		if (rx_flen > 0) {
			/* AW blobs already embed all ACDB POOL + SCLU IMCL links verbatim (4400 B HS / 4112 B SPK). */
			rx_open = voice_gpr_graph_open(VOICE_RX_GPR_PORT, &oob, voice_rx_flt_buf, rx_flen,
			    on_speaker ? "RX_SPEAKER (no_aw_dsp)" : "RX_HANDSET (no_aw_dsp)");
		}
	}
	if (!rx_open) {
		if (fs19xx && rx_blob_sz <= sizeof(voice_rx_flt_buf)) {
			memcpy(voice_rx_flt_buf, rx_blob, rx_blob_sz);
			uint32_t rx_imcl_len = voice_append_rx_imcl(voice_rx_flt_buf, rx_blob_sz, sizeof(voice_rx_flt_buf), on_speaker);
			if (rx_imcl_len > 0) {
				rx_open = voice_gpr_graph_open(VOICE_RX_GPR_PORT, &oob, voice_rx_flt_buf, rx_imcl_len,
				    on_speaker ? "RX_SPEAKER (+imcl)" : "RX_HANDSET (+imcl)");
			}
		}
		if (!rx_open) {
			rx_open = voice_gpr_graph_open(VOICE_RX_GPR_PORT, &oob, rx_blob, rx_blob_sz,
			    on_speaker ? "RX_SPEAKER" : "RX_HANDSET");
		}
		aw_dsp_kept = rx_open && !fs19xx;
	}
	if (!rx_open) {
		goto down;
	}
	/* Register persistent VCPM calibration blobs (0x08001163) directly after GRAPH_OPEN. */
	if (on_speaker) {
		(void)voice_vcal_register_one(VOICE_RX_GPR_PORT, &oob, 0xb0000042u,
		    fs19xx ? garnet_vcal_rx_42_fs : garnet_vcal_rx_42_aw,
		    fs19xx ? (uint32_t)sizeof(garnet_vcal_rx_42_fs) : (uint32_t)sizeof(garnet_vcal_rx_42_aw),
		    &vcal_cursor, "RX", &vcal_rx[0]);
	} else {
		(void)voice_vcal_register_one(VOICE_RX_GPR_PORT, &oob, 0xb0000044u,
		    garnet_vcal_rx_44, (uint32_t)sizeof(garnet_vcal_rx_44),
		    &vcal_cursor, "RX", &vcal_rx[0]);
	}
	(void)voice_vcal_register_one(VOICE_RX_GPR_PORT, &oob, 0xb0000041u,
	    garnet_vcal_rx_41, (uint32_t)sizeof(garnet_vcal_rx_41),
	    &vcal_cursor, "RX", &vcal_rx[1]);
	(void)voice_vcal_register_one(VOICE_RX_GPR_PORT, &oob, 0xb0000040u,
	    garnet_vcal_rx_40, (uint32_t)sizeof(garnet_vcal_rx_40),
	    &vcal_cursor, "RX", &vcal_rx[2]);

	for (uint32_t i = 0; i < tx_n_sg && i < 4u; i++) {
		active_tx_sgs[i] = tx_sgs[i];
	}
	active_tx_n_sg = tx_n_sg;

	tx_open = voice_gpr_graph_open(VOICE_TX_GPR_PORT, &oob, tx_blob, tx_blob_sz,
	    on_speaker ? "TX_SPEAKER" : "TX_HANDSET");
	if (!tx_open) {
		uint32_t drop_sg = on_speaker ? GARNET_VTX_SPK_ECNS_SG : GARNET_VTX_HS_ECNS_SG;
		uint32_t splt_iid = on_speaker ? GARNET_VTX_SPK_SPLT_IID : GARNET_VTX_HS_SPLT_IID;
		uint32_t splt_port = on_speaker ? GARNET_VTX_SPK_SPLT_PORT : GARNET_VTX_HS_SPLT_PORT;
		const char *tx_name = on_speaker ? "TX_SPEAKER" : "TX_HANDSET";
		char label[48];
		uint32_t flen;

		/* Attempt 1: rewrite ECNS container heap_id 2 (LPI) -> 1 (default) on full 3-SG blob. */
		flen = voice_filter_tx_blob(tx_blob, tx_blob_sz, TX_FLT_HEAP_DEFAULT,
		    voice_tx_flt_buf, sizeof(voice_tx_flt_buf));
		if (flen > 0) {
			snprintf(label, sizeof(label), "%s (heap_default)", tx_name);
			tx_open = voice_gpr_graph_open(VOICE_TX_GPR_PORT, &oob, voice_tx_flt_buf, flen, label);
		}

		/* Attempt 2 & 3: bypass failing ECNS SG (0xb000003e/0xb0000046) with direct 2-SG link. */
		if (!tx_open) {
			static const struct {
				uint32_t flags;
				const char *tag;
			} direct_modes[] = {
				{ 0u, "direct_2sg" },
				{ TX_FLT_NO_IMCL, "direct_2sg_no_imcl" },
			};
			for (unsigned di = 0; di < sizeof(direct_modes) / sizeof(direct_modes[0]); di++) {
				uint32_t strm_in_iid = voice_tx_in_mfc ? GARNET_VOICE_TX_MFC_IID : GARNET_VTX_STRM_IN_IID;
				flen = voice_build_direct_tx_blob(tx_blob, tx_blob_sz, drop_sg,
				    splt_iid, splt_port, strm_in_iid, GARNET_VTX_STRM_IN_PORT,
				    direct_modes[di].flags, voice_tx_flt_buf, sizeof(voice_tx_flt_buf));
				if (flen == 0) {
					continue;
				}
				/* Append SCLU CODEC_DMA <-> MAILBOX_TX timer/drift IMCL (0x08001089) first. */
				uint32_t imcl_len = (direct_modes[di].flags & TX_FLT_NO_IMCL) ? 0u :
				    voice_append_tx_imcl(voice_tx_flt_buf, flen, sizeof(voice_tx_flt_buf), on_speaker);
				if (imcl_len > 0) {
					snprintf(label, sizeof(label), "%s (%s+imcl)", tx_name, direct_modes[di].tag);
					tx_open = voice_gpr_graph_open(VOICE_TX_GPR_PORT, &oob, voice_tx_flt_buf, imcl_len, label);
				}
				if (!tx_open) {
					snprintf(label, sizeof(label), "%s (%s)", tx_name, direct_modes[di].tag);
					tx_open = voice_gpr_graph_open(VOICE_TX_GPR_PORT, &oob, voice_tx_flt_buf, flen, label);
				}
				if (tx_open) {
					active_tx_sgs[0] = tx_sgs[0];
					active_tx_sgs[1] = tx_sgs[2];
					active_tx_n_sg = 2u;
					break;
				}
			}
		}

		if (!tx_open) {
			voice_diag_tx_sgs(&oob, tx_blob, tx_blob_sz);
			say("voice: TX open failed after all fallbacks; continuing with RX-only call audio\n");
		}
	}
	if (tx_open) {
		(void)voice_vcal_register_one(VOICE_TX_GPR_PORT, &oob, 0xb000003fu,
		    garnet_vcal_tx_3f, (uint32_t)sizeof(garnet_vcal_tx_3f),
		    &vcal_cursor, "TX", &vcal_tx[0]);
		if (!on_speaker && active_tx_n_sg == 3u && active_tx_sgs[1] == GARNET_VTX_HS_ECNS_SG) {
			(void)voice_vcal_register_one(VOICE_TX_GPR_PORT, &oob, GARNET_VTX_HS_ECNS_SG,
			    garnet_vcal_tx_b1, (uint32_t)sizeof(garnet_vcal_tx_b1),
			    &vcal_cursor, "TX", &vcal_tx[1]);
		}
	}

	{
		const uint32_t vsid_map[] = { GARNET_VOICE_VCPM_IID, VOICE_PARAM_VCPM_VSID_MAP, 4u, 0u, voice_active_vsid, 0u };
		/* libar-pal.so SessionAlsaVoice::payloadSetChannelInfo (0x268680): 0x08001310 = { vsid, num_channels } */
		uint32_t tx_nch = (voice_tx_ch == 2u) ? 2u : 1u;
		const uint32_t tx_ch_info[] = { GARNET_VOICE_VCPM_IID, VOICE_PARAM_VCPM_TX_VOL_PATH, 8u, 0u, voice_active_vsid, tx_nch };

		/* Matches gpr-capture-20261229-154509 t=0.033s-0.036s verbatim:
		 *   RX -> VCPM: 0x080011bc (VSID map)
		 *   TX -> VCPM: 0x08001310 (VSID + channel count)
		 *   RX -> VCPM: 0x0800116b (cal keys: vol_idx=3, boost=0, hd_voice=0) */
		(void)voice_gpr_set_cfg(VOICE_RX_GPR_PORT, GARNET_VOICE_VCPM_IID, vsid_map, sizeof(vsid_map), "VCPM VSID map (RX)");
		if (tx_open) {
			(void)voice_gpr_set_cfg(VOICE_TX_GPR_PORT, GARNET_VOICE_VCPM_IID, tx_ch_info, sizeof(tx_ch_info),
			    tx_nch == 2u ? "VCPM TX ch_info(2ch)" : "VCPM TX ch_info(1ch)");
		}
	}
	(void)voice_vcpm_cal_keys(VOICE_RX_GPR_PORT, voice_vcpm_vol_step, voice_vcpm_hd_voice, "VCPM cal keys RX (pre-start)");
	voice_cfg_rx_nonpersist_cal(VOICE_RX_GPR_PORT, on_speaker, fs19xx);
	voice_cfg_rx_mfc(VOICE_RX_GPR_PORT, on_speaker);

	{
		uint16_t prim_ch = (voice_tdm_ch == 2u) ? 2u : 3u;
		uint32_t prim_mask = (voice_tdm_ch == 2u) ? 3u : 7u;
		uint16_t prim_sync = voice_tdm_sync ? 1u : 0u;
		const struct {
			bool android_direct;
			uint32_t intf_idx;
			uint16_t num_ch;
			uint32_t slot_mask;
			uint16_t sync_mode;
			bool with_clk_attr;
		} rx_tries[] = {
			{ true,  0u, prim_ch, prim_mask, prim_sync, false }, /* Primary: LANE=2, FS=1 (boot-arg overridable; default 3ch/0x7/SHORT_SYNC) */
			{ true,  0u, 3u,      7u,        0u,        true  }, /* fallback: add ACDB CDDE+0x144 CLK_ATTR=4 (0x0800113c) */
			{ true,  0u, 2u,      3u,        0u,        false }, /* fallback: keep LANE=2, FS=1, 2ch, mask=0x3, SHORT_SYNC */
			{ false, 0u, 2u,      3u,        1u,        false }, /* legacy fallback: dst=0x1, 2ch, LONG_SYNC + FS_FACTOR + LANE_CFG */
			{ false, 2u, 2u,      3u,        1u,        false }, /* legacy intf=2 fallback */
		};
		for (unsigned rt = 0; rt < sizeof(rx_tries) / sizeof(rx_tries[0]) && !rx_started; rt++) {
			/* Android 154509 order: t=0.042s MUX_DEMUX 0x4006 -> t=0.045s/0.046s TDM_SINK 0x4200 -> PREPARE -> START. */
			voice_cfg_rx_mux_demux(VOICE_RX_GPR_PORT, rx_tries[rt].num_ch);
			bool cfg_ok = rx_tries[rt].android_direct ?
			    voice_cfg_rx_tdm_android(VOICE_RX_GPR_PORT, fs19xx,
			        rx_tries[rt].intf_idx, rx_tries[rt].num_ch, rx_tries[rt].slot_mask,
			        rx_tries[rt].sync_mode, rx_tries[rt].with_clk_attr) :
			    voice_cfg_rx_tdm_ex(VOICE_RX_GPR_PORT, fs19xx,
			        rx_tries[rt].intf_idx, rx_tries[rt].sync_mode, false);
			if (!cfg_ok) {
				continue;
			}
			if (!voice_gpr_graph_mgmt(VOICE_RX_GPR_PORT, AR_APM_CMD_GRAPH_PREPARE, rx_sgs, rx_n_sg, "RX prepare")) {
				continue;
			}
			rx_started = voice_gpr_graph_mgmt(VOICE_RX_GPR_PORT, AR_APM_CMD_GRAPH_START, rx_sgs, rx_n_sg, "RX start");
			if (!rx_started && rt == 0u) {
				rx_started = voice_diag_start_sgs(VOICE_RX_GPR_PORT, rx_sgs, rx_n_sg, "RX");
			}
		}
		if (!rx_started) {
			goto down;
		}
	}

	if (tx_open) {
		voice_cfg_tx_nonpersist_cal(VOICE_TX_GPR_PORT, on_speaker);
		(void)voice_cfg_tx_dma(VOICE_TX_GPR_PORT, on_speaker);
		if (!voice_gpr_graph_mgmt(VOICE_TX_GPR_PORT, AR_APM_CMD_GRAPH_PREPARE, active_tx_sgs, active_tx_n_sg, "TX prepare") ||
		    !(tx_started = voice_gpr_graph_mgmt(VOICE_TX_GPR_PORT, AR_APM_CMD_GRAPH_START, active_tx_sgs, active_tx_n_sg, "TX start"))) {
			if (!tx_started) {
				tx_started = voice_diag_start_sgs(VOICE_TX_GPR_PORT, active_tx_sgs, active_tx_n_sg, "TX");
			}
			if (!tx_started) {
				say("voice: TX start failed (%u SGs); closing TX and continuing with RX-only call audio\n", active_tx_n_sg);
				voice_vcal_deregister(&oob, &vcal_tx[1], "TX");
				voice_vcal_deregister(&oob, &vcal_tx[0], "TX");
				(void)voice_gpr_graph_mgmt(VOICE_TX_GPR_PORT, AR_APM_CMD_GRAPH_CLOSE, active_tx_sgs, active_tx_n_sg, "TX close");
				tx_open = false;
			}
		}
	}

	/* Ensure software gain blocks are unmuted/unity after graph start (Android 154509 does not
	 * send TX cal keys or 0x41df=0 here; keep software gain unmute as a harmless safeguard). */
	voice_set_unity_gains(on_speaker, tx_started, aw_dsp_kept);

	amp_up = hakios_speaker_start();
	if (amp_up) {
		(void)hakios_speaker_volume(voice_vol_below, 20u);
	}
	say("voice: CALL AUDIO ACTIVE (%llu ms, route=%s, amp=%s, tx_hw=%d, aw_bypass=%d, vcpm_vol=%u, vol_below=%u)\n",
	    (now_us() - began) / 1000ull, on_speaker ? "SPEAKERPHONE" : "EARPIECE", amp_up ? "ON" : "OFF",
	    tx_hw_up, !aw_dsp_kept && !fs19xx ? 1 : 0, voice_vcpm_vol_step, voice_vol_below);
	voice_log_telemetry("t+0s", on_speaker, graph_on_speaker, tx_started);

	uint64_t active_since = now_us();
	bool late_telem_done = false, late5_telem_done = false;
	while (voice_wanted && voice_wanted_vsid == voice_active_vsid && !voice_stopping) {
		if (!late_telem_done && (now_us() - active_since) >= 1500000ull) {
			late_telem_done = true;
			voice_log_telemetry("t+1.5s", on_speaker, graph_on_speaker, tx_started);
		}
		if (!late5_telem_done && (now_us() - active_since) >= 5000000ull) {
			late5_telem_done = true;
			voice_log_telemetry("t+5s", on_speaker, graph_on_speaker, tx_started);
		}
		if (voice_speaker_want != on_speaker) {
			if (voice_reopen_route) {
				say("voice: speaker toggle requested (reopening graphs)\n");
				break;
			}
			on_speaker = voice_speaker_want;
			(void)hakios_speaker_voice_route(true, on_speaker);
			if (amp_up) {
				(void)hakios_speaker_start();
				(void)hakios_speaker_volume(voice_vol_below, 20u);
			}
			say("voice: switched live route -> %s\n", on_speaker ? "SPEAKERPHONE" : "EARPIECE");
			voice_log_telemetry("route_switch", on_speaker, graph_on_speaker, tx_started);
		}
		if (amp_up && !hakios_speaker_healthy()) {
			say("voice: speaker health fault detected; stopping amp\n");
			amp_up = false;
		}
		VOICE_SLEEP_MS(25);
	}

down:
	if (rx_started) {
		/* Matches gpr-capture-20261229-154509 t=69.660s: mute POP_SUPP right before RX GRAPH_STOP.
		 * Must use graph_on_speaker (opened graph's IID), not live on_speaker! (Fixes 170310:12152) */
		uint32_t pop_supp_iid = graph_on_speaker ? GARNET_VOICE_RX_SPK_POP_SUPP_IID : GARNET_VOICE_RX_HS_POP_SUPP_IID;
		const uint32_t rx_pop_mute[] = { pop_supp_iid, VOICE_PARAM_POP_SUPP_MUTE, 4u, 0u, 1u, 0u };
		(void)voice_gpr_set_cfg(VOICE_RX_GPR_PORT, pop_supp_iid, rx_pop_mute, sizeof(rx_pop_mute), "RX POP_SUPP mute");
	}
	if (amp_up) {
		hakios_speaker_stop();
	}
	(void)hakios_speaker_voice_route(false, false);
	if (tx_started) {
		(void)voice_gpr_graph_mgmt(VOICE_TX_GPR_PORT, AR_APM_CMD_GRAPH_STOP, active_tx_sgs, active_tx_n_sg, "TX stop");
	}
	voice_vcal_deregister(&oob, &vcal_tx[1], "TX");
	voice_vcal_deregister(&oob, &vcal_tx[0], "TX");
	if (tx_open) {
		(void)voice_gpr_graph_mgmt(VOICE_TX_GPR_PORT, AR_APM_CMD_GRAPH_CLOSE, active_tx_sgs, active_tx_n_sg, "TX close");
	}
	if (rx_started) {
		(void)voice_gpr_graph_mgmt(VOICE_RX_GPR_PORT, AR_APM_CMD_GRAPH_STOP, rx_sgs, rx_n_sg, "RX stop");
	}
	for (int i = 2; i >= 0; i--) {
		voice_vcal_deregister(&oob, &vcal_rx[i], "RX");
	}
	if (rx_open) {
		(void)voice_gpr_graph_mgmt(VOICE_RX_GPR_PORT, AR_APM_CMD_GRAPH_CLOSE, rx_sgs, rx_n_sg, "RX close");
	}
	voice_oob_release(&oob);
	if (tx_hw_up) {
		(void)hakios_mic_voice_hw(false);
	}
	if (tdm_pins) {
		hakios_sound_voice_pins(false);
	}
	if (tdm_clk) {
		(void)ar_prm_clock(VOICE_GPR_PORT, clk_id, 0u);
	}
	if (lpass_core) {
		(void)ar_prm_hw_core(VOICE_GPR_PORT, AR_PRM_HW_CORE_LPASS, false);
	}
	hakios_mic_voice_hold(false);
	hakios_sound_voice_hold(false);
	say("voice: call audio torn down (%llu ms total; rx=%d/%d tx=%d/%d)\n",
	    (now_us() - began) / 1000ull, rx_open, rx_started, tx_open, tx_started);
}

/* ---- Cross-DSP QMI SSCTL (service 0x2b, msg 0x25 w/ TID + 0x23 fallback) after-powerup notifications ---- */

#define VOICE_SSCTL_SERVICE             0x2bu   /* QMI Subsystem Control (SSCTL) service 43 */
#define VOICE_SSCTL_MSG_SUBSYS_EVENT    0x0023u /* SSCTL_SUBSYS_EVENT_REQ / RESP (classic fallback) */
#define VOICE_SSCTL_MSG_SUBSYS_EV_TID   0x0025u /* SSCTL_SUBSYS_EVENT_WITH_TID_REQ / RESP (Garnet qcom_sysmon.ko) */
#define VOICE_SSCTL_EVT_AFTER_POWERUP   1u      /* SSCTL_SSR_EVENT_AFTER_POWERUP */
#define VOICE_SSCTL_EVT_DRIVEN_FORCED   0u      /* SSCTL_SSR_EVENT_FORCED (Linux qcom_sysmon.c) */
#define VOICE_SSCTL_SUBSYS_NAME_MAX     15u     /* SSCTL_SUBSYS_NAME_LENGTH */

extern const struct hakios_qrtr_ops *hakios_adsp_qrtr(void);
extern const struct hakios_qrtr_ops *hakios_mpss_qrtr(void);

static volatile bool voice_ssctl_running;

/*
 * Encode QMI SSCTL_SUBSYS_EVENT_WITH_TID_REQ (0x0025, Garnet qcom_sysmon.ko send_event @ 0x127c)
 * or classic SSCTL_SUBSYS_EVENT_REQ (0x0023):
 *   7-byte QMI header: type=0x00 (REQ), txn_id (LE16), msg_id (LE16), msg_len (LE16)
 *   TLV 0x01: QMI_DATA_LEN(1 B) + VAR_LEN_ARRAY char subsys_name (no NUL)
 *   TLV 0x02: LE32 event (1 = after_powerup)
 *   TLV 0x03: LE32 transaction_id (only when with_tid=true, i.e. msg_id=0x0025)
 *   TLV 0x10: LE32 evt_driven (0 = forced)
 */
static size_t
voice_ssctl_encode_event_msg(uint8_t *buf, size_t cap, uint16_t txn_id,
    uint16_t msg_id, const char *subsys_name, uint32_t event,
    uint32_t ssctl_tid, bool with_tid, uint32_t evt_driven)
{
	size_t nlen, tlv_len, total;
	uint16_t v16;
	uint32_t v32;
	size_t off = 0;

	if (buf == NULL || subsys_name == NULL) {
		return 0;
	}
	nlen = strlen(subsys_name);
	if (nlen == 0 || nlen > VOICE_SSCTL_SUBSYS_NAME_MAX) {
		return 0;
	}
	/* TLV 0x01: 3 + 1 + nlen; TLV 0x02: 3 + 4; optional TLV 0x03: 3 + 4; TLV 0x10: 3 + 4 */
	tlv_len = (4u + nlen) + 7u + (with_tid ? 7u : 0u) + 7u;
	total = 7u + tlv_len;
	if (total > cap) {
		return 0;
	}

	buf[off++] = 0x00u; /* QMI_REQUEST */
	v16 = txn_id;
	memcpy(buf + off, &v16, 2u); off += 2u;
	v16 = msg_id;
	memcpy(buf + off, &v16, 2u); off += 2u;
	v16 = (uint16_t)tlv_len;
	memcpy(buf + off, &v16, 2u); off += 2u;

	/* TLV 0x01: subsys_name (1-byte length prefix + ASCII bytes) */
	buf[off++] = 0x01u;
	v16 = (uint16_t)(1u + nlen);
	memcpy(buf + off, &v16, 2u); off += 2u;
	buf[off++] = (uint8_t)nlen;
	memcpy(buf + off, subsys_name, nlen); off += nlen;

	/* TLV 0x02: event (4-byte LE enum) */
	buf[off++] = 0x02u;
	v16 = 4u;
	memcpy(buf + off, &v16, 2u); off += 2u;
	v32 = event;
	memcpy(buf + off, &v32, 4u); off += 4u;

	/* TLV 0x03: transaction_id (4-byte LE uint32; Garnet qcom_sysmon.ko 0x0025) */
	if (with_tid) {
		buf[off++] = 0x03u;
		v16 = 4u;
		memcpy(buf + off, &v16, 2u); off += 2u;
		v32 = ssctl_tid;
		memcpy(buf + off, &v32, 4u); off += 4u;
	}

	/* TLV 0x10: evt_driven (4-byte LE enum) */
	buf[off++] = 0x10u;
	v16 = 4u;
	memcpy(buf + off, &v16, 2u); off += 2u;
	v32 = evt_driven;
	memcpy(buf + off, &v32, 4u); off += 4u;

	return off;
}

static bool
voice_ssctl_parse_resp(const uint8_t *data, size_t len, uint16_t expect_txn,
    uint16_t expect_msg_id, uint16_t *result_out, uint16_t *error_out)
{
	uint16_t txn = 0, msg_id = 0, msg_len = 0;
	size_t off;

	if (data == NULL || len < 7u || data[0] != 0x02u) { /* 0x02 = QMI_RESPONSE */
		return false;
	}
	memcpy(&txn, data + 1u, 2u);
	memcpy(&msg_id, data + 3u, 2u);
	memcpy(&msg_len, data + 5u, 2u);
	if (txn != expect_txn || msg_id != expect_msg_id || (size_t)msg_len + 7u > len) {
		return false;
	}
	off = 7u;
	while (off + 3u <= 7u + (size_t)msg_len) {
		uint8_t tlv_type = data[off];
		uint16_t tlv_len = 0;

		memcpy(&tlv_len, data + off + 1u, 2u);
		off += 3u;
		if (off + tlv_len > 7u + (size_t)msg_len) {
			return false;
		}
		if (tlv_type == 0x02u && tlv_len >= 4u) {
			uint16_t res = 0, err = 0;

			memcpy(&res, data + off, 2u);
			memcpy(&err, data + off + 2u, 2u);
			if (result_out != NULL) {
				*result_out = res;
			}
			if (error_out != NULL) {
				*error_out = err;
			}
			return true;
		}
		off += tlv_len;
	}
	return false;
}

struct voice_ssctl_ctx {
	volatile bool found;
	volatile uint32_t srv_node;
	volatile uint32_t srv_port;
	volatile uint32_t srv_ver;
	volatile uint32_t srv_inst;
	uint16_t expect_txn;
	uint16_t expect_msg_id;
	volatile bool answered;
	volatile uint16_t resp_result;
	volatile uint16_t resp_error;
};

static void
voice_ssctl_on_server(void *context, bool arrived, uint32_t service, uint32_t version,
    uint32_t instance, uint32_t node, uint32_t port)
{
	struct voice_ssctl_ctx *ctx = (struct voice_ssctl_ctx *)context;

	if (ctx == NULL || !arrived || service != VOICE_SSCTL_SERVICE || ctx->found) {
		return;
	}
	ctx->srv_node = node;
	ctx->srv_port = port;
	ctx->srv_ver = version;
	ctx->srv_inst = instance;
	ctx->found = true;
}

static void
voice_ssctl_on_receive(void *context, __unused uint32_t node, __unused uint32_t port,
    const void *data, size_t length)
{
	struct voice_ssctl_ctx *ctx = (struct voice_ssctl_ctx *)context;
	uint16_t res = 0, err = 0;

	if (ctx == NULL || ctx->answered) {
		return;
	}
	if (voice_ssctl_parse_resp((const uint8_t *)data, length, ctx->expect_txn,
	    ctx->expect_msg_id, &res, &err)) {
		ctx->resp_result = res;
		ctx->resp_error = err;
		ctx->answered = true;
	}
}

static bool
voice_ssctl_send_and_wait(const struct hakios_qrtr_ops *ops, struct hakios_qrtr_port *port,
    struct voice_ssctl_ctx *ctx, const char *target_dsp, const char *about_subsys,
    uint16_t txn_id, uint16_t msg_id, uint32_t ssctl_tid, bool with_tid, uint32_t resp_timeout_ms)
{
	uint8_t pkt[48];
	size_t pkt_len;
	int err;

	ctx->expect_txn = txn_id;
	ctx->expect_msg_id = msg_id;
	ctx->answered = false;
	ctx->resp_result = 0;
	ctx->resp_error = 0;

	pkt_len = voice_ssctl_encode_event_msg(pkt, sizeof(pkt), txn_id, msg_id,
	    about_subsys, VOICE_SSCTL_EVT_AFTER_POWERUP, ssctl_tid, with_tid,
	    VOICE_SSCTL_EVT_DRIVEN_FORCED);
	if (pkt_len == 0) {
		return false;
	}
	err = ops->send(port, ctx->srv_node, ctx->srv_port, pkt, pkt_len);
	if (err != 0) {
		say("voice: ssctl: %s <- \"%s\" msg %#x send failed (err=%d)\n",
		    target_dsp, about_subsys, msg_id, err);
		return false;
	}
	for (uint32_t ms = 0; ms < resp_timeout_ms && !ctx->answered && !voice_stopping; ms += 10u) {
		VOICE_SLEEP_MS(10);
	}
	if (ctx->answered && ctx->resp_result == 0u && ctx->resp_error == 0u) {
		say("voice: ssctl: %s <- \"%s\" after_powerup msg %#x (node %u port %u ver %u inst %u): OK (result=0, error=0)\n",
		    target_dsp, about_subsys, msg_id, ctx->srv_node, ctx->srv_port, ctx->srv_ver, ctx->srv_inst);
		return true;
	}
	if (ctx->answered) {
		say("voice: ssctl: %s <- \"%s\" after_powerup msg %#x (node %u port %u ver %u inst %u): REFUSED (result=%u, error=%u)\n",
		    target_dsp, about_subsys, msg_id, ctx->srv_node, ctx->srv_port, ctx->srv_ver, ctx->srv_inst,
		    ctx->resp_result, ctx->resp_error);
	} else {
		say("voice: ssctl: %s <- \"%s\" after_powerup msg %#x (node %u port %u ver %u inst %u): TIMEOUT (%u ms)\n",
		    target_dsp, about_subsys, msg_id, ctx->srv_node, ctx->srv_port, ctx->srv_ver, ctx->srv_inst,
		    resp_timeout_ms);
	}
	return false;
}

static bool
voice_ssctl_notify_one(const struct hakios_qrtr_ops *ops, const char *target_dsp,
    const char *about_subsys, uint16_t txn_id, uint32_t lookup_timeout_ms, uint32_t resp_timeout_ms)
{
	struct voice_ssctl_ctx ctx;
	struct hakios_qrtr_port *port;
	int err;
	bool ok;

	if (ops == NULL || ops->open == NULL || ops->send == NULL || ops->lookup == NULL || ops->close == NULL) {
		return false;
	}
	bzero(&ctx, sizeof(ctx));
	port = ops->open(voice_ssctl_on_receive, voice_ssctl_on_server, &ctx);
	if (port == NULL) {
		say("voice: ssctl: %s QRTR port open failed\n", target_dsp);
		return false;
	}
	err = ops->lookup(port, VOICE_SSCTL_SERVICE, 0u, 0u);
	if (err != 0) {
		say("voice: ssctl: %s lookup(0x2b) failed (err=%d)\n", target_dsp, err);
		ops->close(port);
		return false;
	}
	for (uint32_t ms = 0; ms < lookup_timeout_ms && !ctx.found && !voice_stopping; ms += 10u) {
		VOICE_SLEEP_MS(10);
	}
	if (!ctx.found) {
		say("voice: ssctl: %s has no service 0x2b (waited %u ms)\n", target_dsp, lookup_timeout_ms);
		ops->close(port);
		return false;
	}
	/* Primary: msg 0x0025 (WITH_TID) matching Garnet's live qcom_sysmon.ko send_event @ 0x127c.
	 * Fallback: msg 0x0023 (classic without TLV 0x03) if refused or timed out. */
	ok = voice_ssctl_send_and_wait(ops, port, &ctx, target_dsp, about_subsys,
	    txn_id, VOICE_SSCTL_MSG_SUBSYS_EV_TID, txn_id, true, resp_timeout_ms);
	if (!ok && !voice_stopping) {
		ok = voice_ssctl_send_and_wait(ops, port, &ctx, target_dsp, about_subsys,
		    (uint16_t)(txn_id + 0x10u), VOICE_SSCTL_MSG_SUBSYS_EVENT, 0u, false, resp_timeout_ms);
	}
	ops->close(port);
	return ok;
}

/*
 * Wait for both ADSP and MPSS QRTR links, then send each DSP the other's SSCTL after-powerup notice:
 *   1. modem (mpss) <- "adsp"  after_powerup
 *   2. audio (adsp) <- "modem" after_powerup
 * Returns bitmask: bit 0 = mpss acked, bit 1 = adsp acked.
 */
static uint32_t
voice_ssctl_sync_both(uint32_t link_wait_ms, uint32_t lookup_timeout_ms, uint32_t resp_timeout_ms)
{
	const struct hakios_qrtr_ops *adsp_ops = NULL;
	const struct hakios_qrtr_ops *mpss_ops = NULL;
	uint32_t mask = 0;

	for (uint32_t ms = 0; !voice_stopping; ms += 50u) {
		adsp_ops = hakios_adsp_qrtr();
		mpss_ops = hakios_mpss_qrtr();
		if (adsp_ops != NULL && mpss_ops != NULL) {
			break;
		}
		if (ms >= link_wait_ms) {
			break;
		}
		VOICE_SLEEP_MS(50);
	}
	if (adsp_ops == NULL || mpss_ops == NULL) {
		say("voice: ssctl: skipped (adsp_qrtr=%d mpss_qrtr=%d after %u ms)\n",
		    adsp_ops != NULL ? 1 : 0, mpss_ops != NULL ? 1 : 0, link_wait_ms);
		return 0u;
	}
	if (voice_ssctl_notify_one(mpss_ops, "mpss", "adsp", 1u, lookup_timeout_ms, resp_timeout_ms)) {
		mask |= 1u;
	}
	if (voice_ssctl_notify_one(adsp_ops, "adsp", "modem", 2u, lookup_timeout_ms, resp_timeout_ms)) {
		mask |= 2u;
	}
	say("voice: ssctl: cross-DSP notify done (mpss<-adsp=%u, adsp<-modem=%u)\n",
	    mask & 1u, (mask >> 1u) & 1u);
	hakios_adsp_qrtr_bridge_stats("post_ssctl");
	hakios_mpss_qrtr_bridge_stats("post_ssctl");
	hakios_adsp_smem_cross_dsp_telemetry("post_ssctl");
	return mask;
}

static void
voice_ssctl_thread(__unused void *parameter, __unused wait_result_t result)
{
	(void)voice_ssctl_sync_both(60000u, 3000u, 2000u);
	voice_ssctl_running = false;
	thread_terminate(current_thread());
}

static void
voice_thread(__unused void *parameter, __unused wait_result_t result)
{
	say("voice: READY (Garnet SM7435 AudioReach OOB ACDBv3 graphs: AW88261+FS1945, RX 0x4200, TX 0x43af/0x43ad, VCPM 4)\n");
	while (!voice_stopping) {
		bool last_speaker;
		uint32_t session_gen;

		if (!voice_wanted) {
			VOICE_SLEEP_MS(25);
			continue;
		}
		last_speaker = voice_speaker_want;
		session_gen = voice_req_gen;
		voice_run_session();
		/* If the session exited without voice_wanted clearing (e.g. graph open failed on this
		 * call), wait for the call to end, a new call request (voice_req_gen changed while
		 * teardown was in flight), or a speaker route change when voice_reopen_route=1. */
		while (voice_wanted && voice_wanted_vsid == voice_active_vsid &&
		    voice_req_gen == session_gen && !voice_stopping &&
		    !(voice_reopen_route && voice_speaker_want != last_speaker)) {
			VOICE_SLEEP_MS(50);
		}
	}
	voice_started = false;
	thread_terminate(current_thread());
}

void
hakios_adsp_voice_slot(bool on, int slot)
{
	uint32_t vsid = (slot == 2) ? GARNET_VOICE_VSID_SIM2 : GARNET_VOICE_VSID_SIM1;

	if (on != voice_wanted || (on && vsid != voice_wanted_vsid)) {
		say("voice: call audio %s (slot %d, VSID %#x)\n", on ? "REQUESTED" : "ENDED", slot == 2 ? 2 : 1, vsid);
	}
	if (on) {
		if (!voice_wanted || vsid != voice_wanted_vsid) {
			voice_req_gen++;
		}
		voice_wanted_vsid = vsid;
	}
	voice_wanted = on;
	if (!on) {
		voice_speaker_want = false;
	}
}

void
hakios_adsp_voice_speaker(bool on)
{
	say("voice: iOS selects %s\n", on ? "SPEAKERPHONE" : "EARPIECE");
	voice_speaker_want = on;
}

void
hakios_voice_dsp_up(void)
{
	uint32_t on = 1;
	thread_t thread;

	if (!hakios_adsp_is_gpr()) {
		say("voice: disabled (DSP does not use AudioReach/GPR)\n");
		return;
	}
	PE_parse_boot_argn("voice_audio", &on, sizeof(on));
	PE_parse_boot_argn("voice_rx_rate", &voice_rx_rate_arg, sizeof(voice_rx_rate_arg));
	PE_parse_boot_argn("voice_reopen_route", &voice_reopen_route, sizeof(voice_reopen_route));
	PE_parse_boot_argn("voice_rx_bypass_aw", &voice_rx_bypass_aw, sizeof(voice_rx_bypass_aw));
	PE_parse_boot_argn("voice_vcpm_vol", &voice_vcpm_vol_step, sizeof(voice_vcpm_vol_step));
	PE_parse_boot_argn("voice_vcpm_hd", &voice_vcpm_hd_voice, sizeof(voice_vcpm_hd_voice));
	PE_parse_boot_argn("voice_tx_ch", &voice_tx_ch, sizeof(voice_tx_ch));
	PE_parse_boot_argn("voice_tx_in_mfc", &voice_tx_in_mfc, sizeof(voice_tx_in_mfc));
	PE_parse_boot_argn("voice_tdm_sync", &voice_tdm_sync, sizeof(voice_tdm_sync));
	PE_parse_boot_argn("voice_tdm_ch", &voice_tdm_ch, sizeof(voice_tdm_ch));
	PE_parse_boot_argn("voice_tdm_dst_apm", &voice_tdm_dst_apm, sizeof(voice_tdm_dst_apm));
	PE_parse_boot_argn("voice_vol", &voice_vol_below, sizeof(voice_vol_below));
	if (voice_vol_below > HAKIOS_AUDIO_BELOW_MOST) {
		voice_vol_below = HAKIOS_AUDIO_BELOW_MOST;
	}
	if (on == 0) {
		say("voice: disabled by voice_audio=0\n");
		return;
	}
	voice_stopping = false;
	voice_started = true;
	if (kernel_thread_start(voice_thread, NULL, &thread) != KERN_SUCCESS) {
		voice_started = false;
		say("voice: failed to start thread\n");
		return;
	}
	thread_deallocate(thread);
	voice_ssctl_running = true;
	if (kernel_thread_start(voice_ssctl_thread, NULL, &thread) != KERN_SUCCESS) {
		voice_ssctl_running = false;
		say("voice: ssctl: failed to start thread\n");
	} else {
		thread_deallocate(thread);
	}
}

void
hakios_voice_dsp_down(void)
{
	voice_stopping = true;
	voice_wanted = false;
	for (unsigned ms = 0; ms < 2000 && (voice_started || voice_ssctl_running); ms += 10) {
		VOICE_SLEEP_MS(10);
	}
}
