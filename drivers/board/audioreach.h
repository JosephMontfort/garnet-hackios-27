/*
 * Minimal Qualcomm AudioReach / SPF (GPR) definitions & helpers shared by board/sound.c and board/mic.c.
 * Constants and packet layouts match Linux mainline sound/soc/qcom/qdsp6/{audioreach.h,q6apm.c,q6prm.c}.
 */
#ifndef _HAKIOS_AUDIOREACH_H_
#define _HAKIOS_AUDIOREACH_H_

#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <sys/board/audio.h>

#define AR_GPR_APM_IID                  1u
#define AR_GPR_PRM_IID                  2u
#define AR_GPR_BASIC_RSP_RESULT         0x02001005u

/* Q6PRM */
#define AR_PRM_CMD_REQUEST_HW_RSC       0x0100100Fu
#define AR_PRM_CMD_RSP_REQUEST_HW_RSC   0x02001002u
#define AR_PRM_CMD_RELEASE_HW_RSC       0x01001010u
#define AR_PRM_CMD_RSP_RELEASE_HW_RSC   0x02001003u
#define AR_PARAM_ID_RSC_HW_CORE         0x08001032u
#define AR_PARAM_ID_RSC_AUDIO_HW_CLK    0x0800102Cu
#define AR_PRM_HW_CORE_LPASS            1u
#define AR_PRM_HW_CORE_DCODEC           2u
#define AR_PRM_CLK_ID_PRI_MI2S_IBIT     0x100u
#define AR_PRM_CLK_ID_VA_CORE_MCLK      0x307u
#define AR_PRM_CLK_ID_TX_CORE_MCLK      0x30Cu
#define AR_PRM_CLK_ID_TX_CORE_NPL_MCLK  0x30Du
#define AR_PRM_CLK_SRC_INTERNAL         1u

/* Q6APM commands & responses */
#define AR_APM_CMD_GRAPH_OPEN           0x01001000u
#define AR_APM_CMD_GRAPH_PREPARE        0x01001001u
#define AR_APM_CMD_GRAPH_START          0x01001002u
#define AR_APM_CMD_GRAPH_STOP           0x01001003u
#define AR_APM_CMD_GRAPH_CLOSE          0x01001004u
#define AR_APM_CMD_SET_CFG              0x01001006u
#define AR_APM_CMD_SHARED_MEM_MAP       0x0100100Cu
#define AR_APM_CMD_SHARED_MEM_UNMAP     0x0100100Du
#define AR_APM_CMD_RSP_SHARED_MEM_MAP   0x02001001u

/* Data commands & events */
#define AR_DATA_CMD_WR_SH_MEM_EP_V2     0x0400100Au
#define AR_DATA_CMD_WR_SH_MEM_EP_FMT    0x04001001u
#define AR_DATA_CMD_RD_SH_MEM_EP_V2     0x0400100Bu
#define AR_DATA_RSP_WR_SH_MEM_EP_DONE   0x05001004u
#define AR_DATA_RSP_RD_SH_MEM_EP_DONE   0x05001005u

/* Module IDs (verified in Garnet Mise_acdb_cal.acdb & Linux sound/soc/qcom/qdsp6/audioreach.h) */
#define AR_MOD_WR_SHARED_MEM_EP         0x07001000u
#define AR_MOD_RD_SHARED_MEM_EP         0x07001001u
#define AR_MOD_PCM_CNV                  0x07001003u
#define AR_MOD_PCM_ENC                  0x07001004u
#define AR_MOD_PCM_DEC                  0x07001005u
#define AR_MOD_I2S_SINK                 0x0700100Au
#define AR_MOD_TDM_SINK                 0x0700100Eu /* 0x0700101A was MODULE_ID_DATA_LOGGING! */
#define AR_MOD_TDM_SOURCE               0x0700100Fu
#define AR_MOD_MFC                      0x07001015u
#define AR_MOD_CODEC_DMA_SOURCE         0x07001024u

/* Media format & container capability IDs */
#define AR_MEDIA_FMT_ID_PCM             0x09001000u
#define AR_CONTAINER_CAP_ID_GC          0x0B001001u
#define AR_SG_PERF_LOW_LATENCY          2u
#define AR_SG_DIR_TX                    1u
#define AR_SG_DIR_RX                    2u
#define AR_SG_SCENARIO_PLAYBACK         1u
#define AR_SG_SCENARIO_RECORD           2u
#define AR_CONT_POS_STREAM              1u
#define AR_CONT_POS_GLOBAL_DEV          4u
#define AR_PROC_DOMAIN_ADSP             2u
#define AR_PCM_INTERLEAVED              1u
#define AR_PCM_DEINTERLEAVED_UNPACKED   3u

/* APM Parameter IDs */
#define AR_APM_PARAM_CONTAINER_CFG      0x08001000u
#define AR_APM_PARAM_SUB_GRAPH_CFG      0x08001001u
#define AR_APM_PARAM_MODULE_LIST        0x08001002u
#define AR_APM_PARAM_MODULE_PROP        0x08001003u
#define AR_APM_PARAM_MODULE_CONN        0x08001004u
#define AR_APM_PARAM_SUB_GRAPH_LIST     0x08001005u
#define AR_APM_PARAM_PCM_OUTPUT         0x08001008u
#define AR_APM_PARAM_MEDIA_FORMAT       0x0800100Cu
#define AR_APM_PARAM_HW_EP_MF_CFG       0x08001017u
#define AR_APM_PARAM_HW_EP_FS_FACTOR    0x08001018u
#define AR_APM_PARAM_I2S_INTF_CFG       0x08001019u
#define AR_APM_PARAM_TDM_INTF_CFG       0x0800101Bu /* verified in Garnet Mise_acdb_cal.acdb (5 hits; 0x101A=0) */
#define AR_APM_PARAM_CODEC_DMA_INTF_CFG 0x08001063u
#define AR_APM_PARAM_TDM_LANE_CFG       0x0800106Au /* struct { uint16_t lane_mask, reserved; } = { 2, 0 } (NOT DMA_DATA_ALIGN 0x08001233) */
#define AR_APM_PARAM_HW_EP_DMA_ALIGN    AR_APM_PARAM_TDM_LANE_CFG /* legacy alias; kept for existing callers/tests */
#define AR_APM_PARAM_HW_EP_POWER_MODE   0x08001176u

/* Properties */
#define AR_SG_PROP_PERF_MODE            0x0800100Eu
#define AR_SG_PROP_DIRECTION            0x0800100Fu
#define AR_SG_PROP_SCENARIO_ID          0x08001010u
#define AR_CONT_PROP_CAPABILITY_LIST    0x08001011u
#define AR_CONT_PROP_GRAPH_POS          0x08001012u
#define AR_CONT_PROP_STACK_SIZE         0x08001013u
#define AR_CONT_PROP_PROC_DOMAIN        0x08001014u
#define AR_MOD_PROP_PORT_INFO           0x08001015u

#define AR_ALIGN8(n)                    (((n) + 7u) & ~7u)

struct ar_cmd_header {
	uint32_t addr_lsw, addr_msw, mem_map_handle, payload_size;
} __attribute__((packed));

struct ar_param_data {
	uint32_t module_iid, param_id, param_size, error_code;
} __attribute__((packed));

struct ar_prop_data {
	uint32_t prop_id, prop_size;
} __attribute__((packed));

struct ar_media_fmt_pcm {
	uint32_t data_format, fmt_id, payload_size;
	uint32_t sample_rate;
	uint16_t bit_width, alignment, bits_per_sample, q_factor, endianness, num_channels;
	uint8_t channel_map[4];
} __attribute__((packed));

static inline bool
ar_gpr_ok(const struct hakios_apr_answer *ans, uint32_t expected_opcode)
{
	if (ans->opcode == AR_GPR_BASIC_RSP_RESULT) {
		return ans->length >= 8 && ans->words[1] == 0;
	}
	return expected_opcode != 0 && ans->opcode == expected_opcode;
}

static inline bool
ar_prm_hw_core(uint32_t src_port, uint32_t hw_block_id, bool on)
{
	struct {
		struct ar_cmd_header hdr;
		struct ar_param_data param;
		uint32_t hw_clk_id;
	} __attribute__((packed)) req;
	struct hakios_apr_answer ans;
	uint32_t opcode = on ? AR_PRM_CMD_REQUEST_HW_RSC : AR_PRM_CMD_RELEASE_HW_RSC;
	uint32_t rsp = on ? AR_PRM_CMD_RSP_REQUEST_HW_RSC : AR_PRM_CMD_RSP_RELEASE_HW_RSC;

	bzero(&req, sizeof(req));
	req.hdr.payload_size = sizeof(req) - sizeof(req.hdr);
	req.param.module_iid = AR_GPR_PRM_IID;
	req.param.param_id = AR_PARAM_ID_RSC_HW_CORE;
	req.param.param_size = 4;
	req.hw_clk_id = hw_block_id;
	return hakios_adsp_gpr(src_port, AR_GPR_PRM_IID, 0, opcode, &req, sizeof(req), 1000, &ans) &&
	       ans.opcode == rsp && (!on || (ans.length >= 8 && ans.words[1] == 0));
}

static inline bool
ar_prm_clock(uint32_t src_port, uint32_t clk_id, uint32_t freq_hz)
{
	struct {
		struct ar_cmd_header hdr;
		struct ar_param_data param;
		uint32_t num_clk_id;
		uint32_t clk_id;
		uint32_t clk_freq_hz;
		uint32_t clk_attri;
		uint32_t clk_root;
	} __attribute__((packed)) req;
	struct {
		struct ar_cmd_header hdr;
		struct ar_param_data param;
		uint32_t num_clk_id;
		uint32_t clk_id;
	} __attribute__((packed)) rel;
	struct hakios_apr_answer ans;

	if (freq_hz != 0) {
		bzero(&req, sizeof(req));
		req.hdr.payload_size = sizeof(req) - sizeof(req.hdr);
		req.param.module_iid = AR_GPR_PRM_IID;
		req.param.param_id = AR_PARAM_ID_RSC_AUDIO_HW_CLK;
		req.param.param_size = sizeof(req) - sizeof(req.hdr) - sizeof(req.param);
		req.num_clk_id = 1;
		req.clk_id = clk_id;
		req.clk_freq_hz = freq_hz;
		req.clk_attri = AR_PRM_CLK_SRC_INTERNAL;
		req.clk_root = 0;
		return hakios_adsp_gpr(src_port, AR_GPR_PRM_IID, 0, AR_PRM_CMD_REQUEST_HW_RSC, &req, sizeof(req), 1000, &ans) &&
		       ans.opcode == AR_PRM_CMD_RSP_REQUEST_HW_RSC && ans.length >= 8 && ans.words[1] == 0;
	}
	bzero(&rel, sizeof(rel));
	rel.hdr.payload_size = sizeof(rel) - sizeof(rel.hdr);
	rel.param.module_iid = AR_GPR_PRM_IID;
	rel.param.param_id = AR_PARAM_ID_RSC_AUDIO_HW_CLK;
	rel.param.param_size = sizeof(rel) - sizeof(rel.hdr) - sizeof(rel.param);
	rel.num_clk_id = 1;
	rel.clk_id = clk_id;
	return hakios_adsp_gpr(src_port, AR_GPR_PRM_IID, 0, AR_PRM_CMD_RELEASE_HW_RSC, &rel, sizeof(rel), 1000, &ans) &&
	       ans.opcode == AR_PRM_CMD_RSP_RELEASE_HW_RSC;
}

static inline bool
ar_apm_shmem_map_ex(uint32_t src_port, uint64_t phys, uint32_t bytes, uint32_t *handle_out, struct hakios_apr_answer *ans_out)
{
	struct {
		uint16_t mem_pool_id, num_regions;
		uint32_t property_flag;
		uint32_t addr_lsw, addr_msw, size_bytes;
	} __attribute__((packed)) map = { 3, 1, 0, (uint32_t)phys, (uint32_t)(phys >> 32), (bytes + 4095u) & ~4095u };
	struct hakios_apr_answer ans;

	bzero(&ans, sizeof(ans));
	if (!hakios_adsp_gpr(src_port, AR_GPR_APM_IID, 0, AR_APM_CMD_SHARED_MEM_MAP, &map, sizeof(map), 1000, &ans)) {
		if (ans_out != NULL) {
			*ans_out = ans;
		}
		return false;
	}
	if (ans_out != NULL) {
		*ans_out = ans;
	}
	if (ans.opcode != AR_APM_CMD_RSP_SHARED_MEM_MAP || ans.length < 4) {
		return false;
	}
	*handle_out = ans.words[0];
	return true;
}

static inline bool
ar_apm_shmem_map(uint32_t src_port, uint64_t phys, uint32_t bytes, uint32_t *handle_out)
{
	return ar_apm_shmem_map_ex(src_port, phys, bytes, handle_out, NULL);
}

static inline void
ar_apm_shmem_unmap(uint32_t src_port, uint32_t handle)
{
	struct hakios_apr_answer ans;

	(void)hakios_adsp_gpr(src_port, AR_GPR_APM_IID, 0, AR_APM_CMD_SHARED_MEM_UNMAP, &handle, sizeof(handle), 1000, &ans);
}

/* Exact 28-byte PARAM_ID_TDM_INTF_CFG (0x0800101B) payload verified against Garnet Mise_acdb_cal.acdb @ 0x120ec6,
 * hakios.sound_shennong.c, Tb710fuAudioReach.c, and UniXNU-zorn ShengAudioReach.c. */
struct ar_tdm_intf_cfg {
	uint32_t lpaif_type;
	uint32_t intf_idx;
	uint16_t sync_src;              /* 1 = INTERNAL */
	uint16_t ctrl_data_oe;          /* 1 = enable data output */
	uint32_t slot_mask;             /* bitmask of active slots */
	uint16_t nslots;                /* total slots per frame */
	uint16_t slot_width;            /* bits per slot */
	uint16_t sync_mode;             /* 0 = short sync, 1 = long sync */
	uint16_t sync_invert;           /* 0 = normal, 1 = inverted */
	uint16_t sync_data_delay;       /* 0/1/2 bit delay after frame sync */
	uint16_t reserved;
} __attribute__((packed));

#define AR_APM_PARAM_HW_EP_CLK_ATTR     0x0800113Cu /* PARAM_HW_EP_CLK_ATTR {0,0,4,0} (Garnet ACDB + Sheng/Uke/shennong) */

/* Payload for DATA_CMD_WR_SH_MEM_EP_DATA_BUFFER_V2 (0x0400100A): 11 words (44 B). */
struct ar_wr_data_buf_v2 {
	uint32_t addr_lsw, addr_msw, handle, size;
	uint32_t ts_lsw, ts_msw, flags;
	uint32_t md_addr_lsw, md_addr_msw, md_handle, md_size;
} __attribute__((packed));

/* Multi-subgraph APM graph management (PREPARE/START/STOP/CLOSE in one transaction per ShengAudioReach.c). */
static inline bool
ar_apm_graph_mgmt_list_ex(uint32_t src_port, uint32_t opcode, const uint32_t *sg_ids, uint32_t count,
    struct hakios_apr_answer *ans_out)
{
	struct {
		struct ar_cmd_header hdr;
		struct ar_param_data param;
		uint32_t num_sub_graphs;
		uint32_t sg_ids[5];
	} __attribute__((packed)) cmd;
	struct hakios_apr_answer ans;
	uint32_t raw_body, aligned_body, send_len;
	bool sent;

	if (count == 0 || count > 4) {
		return false;
	}
	bzero(&cmd, sizeof(cmd));
	bzero(&ans, sizeof(ans));
	raw_body = 4u + 4u * count;
	aligned_body = AR_ALIGN8(raw_body);
	cmd.hdr.payload_size = (uint32_t)sizeof(cmd.param) + aligned_body;
	cmd.param.module_iid = AR_GPR_APM_IID;
	cmd.param.param_id = AR_APM_PARAM_SUB_GRAPH_LIST;
	cmd.param.param_size = aligned_body;
	cmd.num_sub_graphs = count;
	for (uint32_t i = 0; i < count; i++) {
		cmd.sg_ids[i] = sg_ids[i];
	}
	send_len = (uint32_t)sizeof(cmd.hdr) + (uint32_t)sizeof(cmd.param) + aligned_body;
	sent = hakios_adsp_gpr(src_port, AR_GPR_APM_IID, 0, opcode, &cmd, send_len, 1000, &ans);
	if (ans_out != NULL) {
		*ans_out = ans;
	}
	return sent && ar_gpr_ok(&ans, 0);
}

static inline bool
ar_apm_graph_mgmt_ex(uint32_t src_port, uint32_t opcode, uint32_t sg_id, struct hakios_apr_answer *ans_out)
{
	return ar_apm_graph_mgmt_list_ex(src_port, opcode, &sg_id, 1, ans_out);
}

static inline bool
ar_apm_graph_mgmt(uint32_t src_port, uint32_t opcode, uint32_t sg_id)
{
	return ar_apm_graph_mgmt_ex(src_port, opcode, sg_id, NULL);
}

/* Open a 1-subgraph, 1-container, 1-module device graph (matches Sheng/Caihong/Tb710fu/Fuxi). */
static inline bool
ar_apm_graph_open_1mod_ex(uint32_t src_port, uint32_t sg_id, uint32_t direction, uint32_t scenario_id, uint32_t cont_id,
    uint32_t graph_pos, uint32_t mod_id, uint32_t mod_iid, uint32_t max_ip, uint32_t max_op,
    struct hakios_apr_answer *ans_out)
{
	struct {
		struct ar_cmd_header hdr;
		/* 1. SubGraph config: body = 4 + 8 + 3*12 = 48 (8-aligned) */
		struct ar_param_data sg_param;
		uint32_t num_sg, sg_id, sg_num_prop;
		struct ar_prop_data sg_p1; uint32_t perf_mode;
		struct ar_prop_data sg_p2; uint32_t direction;
		struct ar_prop_data sg_p3; uint32_t scenario;
		/* 2. Container config: body = 4 + 8 + 16 + 3*12 = 64 (8-aligned) */
		struct ar_param_data cont_param;
		uint32_t num_cont, cont_id, cont_num_prop;
		struct ar_prop_data c_p1; uint32_t num_caps, cap_id;
		struct ar_prop_data c_p2; uint32_t graph_pos;
		struct ar_prop_data c_p3; uint32_t stack_sz;
		struct ar_prop_data c_p4; uint32_t proc_dom;
		/* 3. Module list: body = 4 + 12 + 8 = 24 (8-aligned) */
		struct ar_param_data ml_param;
		uint32_t num_ml, ml_sg_id, ml_cont_id, ml_num_mod;
		uint32_t m0_id, m0_iid;
		/* 4. Module properties: body = 4 + 24 = 28 -> padded to 32 */
		struct ar_param_data mp_param;
		uint32_t num_mp;
		uint32_t mp0_iid, mp0_nprop; struct ar_prop_data mp0_p; uint32_t mp0_ip, mp0_op;
		uint32_t mp_pad;
		/* 5. Module connections: body = 4 -> padded to 8 */
		struct ar_param_data mc_param;
		uint32_t num_conn, mc_pad;
	} __attribute__((packed)) pkt;
	struct hakios_apr_answer ans;
	bool sent;

	bzero(&pkt, sizeof(pkt));
	bzero(&ans, sizeof(ans));
	pkt.hdr.payload_size = sizeof(pkt) - sizeof(pkt.hdr);

	pkt.sg_param = (struct ar_param_data){ AR_GPR_APM_IID, AR_APM_PARAM_SUB_GRAPH_CFG, 48, 0 };
	pkt.num_sg = 1; pkt.sg_id = sg_id; pkt.sg_num_prop = 3;
	pkt.sg_p1 = (struct ar_prop_data){ AR_SG_PROP_PERF_MODE, 4 };   pkt.perf_mode = AR_SG_PERF_LOW_LATENCY;
	pkt.sg_p2 = (struct ar_prop_data){ AR_SG_PROP_DIRECTION, 4 };   pkt.direction = direction;
	pkt.sg_p3 = (struct ar_prop_data){ AR_SG_PROP_SCENARIO_ID, 4 }; pkt.scenario = scenario_id;

	pkt.cont_param = (struct ar_param_data){ AR_GPR_APM_IID, AR_APM_PARAM_CONTAINER_CFG, 64, 0 };
	pkt.num_cont = 1; pkt.cont_id = cont_id; pkt.cont_num_prop = 4;
	pkt.c_p1 = (struct ar_prop_data){ AR_CONT_PROP_CAPABILITY_LIST, 8 }; pkt.num_caps = 1; pkt.cap_id = AR_CONTAINER_CAP_ID_GC;
	pkt.c_p2 = (struct ar_prop_data){ AR_CONT_PROP_GRAPH_POS, 4 };       pkt.graph_pos = graph_pos;
	pkt.c_p3 = (struct ar_prop_data){ AR_CONT_PROP_STACK_SIZE, 4 };      pkt.stack_sz = 8192;
	pkt.c_p4 = (struct ar_prop_data){ AR_CONT_PROP_PROC_DOMAIN, 4 };     pkt.proc_dom = AR_PROC_DOMAIN_ADSP;

	pkt.ml_param = (struct ar_param_data){ AR_GPR_APM_IID, AR_APM_PARAM_MODULE_LIST, 24, 0 };
	pkt.num_ml = 1; pkt.ml_sg_id = sg_id; pkt.ml_cont_id = cont_id; pkt.ml_num_mod = 1;
	pkt.m0_id = mod_id; pkt.m0_iid = mod_iid;

	pkt.mp_param = (struct ar_param_data){ AR_GPR_APM_IID, AR_APM_PARAM_MODULE_PROP, 32, 0 };
	pkt.num_mp = 1;
	pkt.mp0_iid = mod_iid; pkt.mp0_nprop = 1;
	pkt.mp0_p = (struct ar_prop_data){ AR_MOD_PROP_PORT_INFO, 8 }; pkt.mp0_ip = max_ip; pkt.mp0_op = max_op;

	pkt.mc_param = (struct ar_param_data){ AR_GPR_APM_IID, AR_APM_PARAM_MODULE_CONN, 8, 0 };
	pkt.num_conn = 0;

	sent = hakios_adsp_gpr(src_port, AR_GPR_APM_IID, 0, AR_APM_CMD_GRAPH_OPEN, &pkt, sizeof(pkt), 1000, &ans);
	if (ans_out != NULL) {
		*ans_out = ans;
	}
	return sent && ar_gpr_ok(&ans, 0);
}

/* Open a 1-subgraph, 1-container, 3-module stream graph with 3 links (exact Sheng/Caihong/Tb710fu/Fuxi layout).
 *   Playback: m0=WR_SHMEM -> m1=PCM_DEC -> m2=PCM_CNV -> external TDM_SINK (links: m0->m1, m1->m2, m2->ext_dst_iid).
 *   Capture:  external CODEC_DMA_SOURCE -> m0=PCM_CNV -> m1=PCM_ENC -> m2=RD_SHMEM (links: ext_src->m0, m0->m1, m1->m2). */
static inline bool
ar_apm_graph_open_3mod_link_ex(uint32_t src_port, uint32_t sg_id, uint32_t direction, uint32_t scenario_id, uint32_t cont_id,
    uint32_t graph_pos,
    uint32_t m0_id, uint32_t m0_iid, uint32_t m0_ip, uint32_t m0_op,
    uint32_t m1_id, uint32_t m1_iid, uint32_t m1_ip, uint32_t m1_op,
    uint32_t m2_id, uint32_t m2_iid, uint32_t m2_ip, uint32_t m2_op,
    uint32_t l0_src, uint32_t l0_dst,
    uint32_t l1_src, uint32_t l1_dst,
    uint32_t l2_src, uint32_t l2_dst,
    struct hakios_apr_answer *ans_out)
{
	struct {
		struct ar_cmd_header hdr;
		struct ar_param_data sg_param;
		uint32_t num_sg, sg_id, sg_num_prop;
		struct ar_prop_data sg_p1; uint32_t perf_mode;
		struct ar_prop_data sg_p2; uint32_t direction;
		struct ar_prop_data sg_p3; uint32_t scenario;
		struct ar_param_data cont_param;
		uint32_t num_cont, cont_id, cont_num_prop;
		struct ar_prop_data c_p1; uint32_t num_caps, cap_id;
		struct ar_prop_data c_p2; uint32_t graph_pos;
		struct ar_prop_data c_p3; uint32_t stack_sz;
		struct ar_prop_data c_p4; uint32_t proc_dom;
		/* 3. Module list: body = 4 + 12 + 3*8 = 40 (8-aligned) */
		struct ar_param_data ml_param;
		uint32_t num_ml, ml_sg_id, ml_cont_id, ml_num_mod;
		uint32_t m0_id, m0_iid, m1_id, m1_iid, m2_id, m2_iid;
		/* 4. Module properties: body = 4 + 3*24 = 76 -> padded to 80 */
		struct ar_param_data mp_param;
		uint32_t num_mp;
		uint32_t mp0_iid, mp0_nprop; struct ar_prop_data mp0_p; uint32_t mp0_ip, mp0_op;
		uint32_t mp1_iid, mp1_nprop; struct ar_prop_data mp1_p; uint32_t mp1_ip, mp1_op;
		uint32_t mp2_iid, mp2_nprop; struct ar_prop_data mp2_p; uint32_t mp2_ip, mp2_op;
		uint32_t mp_pad;
		/* 5. Module connections: body = 4 + 3*16 = 52 -> padded to 56 */
		struct ar_param_data mc_param;
		uint32_t num_conn;
		uint32_t c0_s, c0_sp, c0_d, c0_dp;
		uint32_t c1_s, c1_sp, c1_d, c1_dp;
		uint32_t c2_s, c2_sp, c2_d, c2_dp;
		uint32_t mc_pad;
	} __attribute__((packed)) pkt;
	struct hakios_apr_answer ans;
	bool sent;

	bzero(&pkt, sizeof(pkt));
	bzero(&ans, sizeof(ans));
	pkt.hdr.payload_size = sizeof(pkt) - sizeof(pkt.hdr);

	pkt.sg_param = (struct ar_param_data){ AR_GPR_APM_IID, AR_APM_PARAM_SUB_GRAPH_CFG, 48, 0 };
	pkt.num_sg = 1; pkt.sg_id = sg_id; pkt.sg_num_prop = 3;
	pkt.sg_p1 = (struct ar_prop_data){ AR_SG_PROP_PERF_MODE, 4 };   pkt.perf_mode = AR_SG_PERF_LOW_LATENCY;
	pkt.sg_p2 = (struct ar_prop_data){ AR_SG_PROP_DIRECTION, 4 };   pkt.direction = direction;
	pkt.sg_p3 = (struct ar_prop_data){ AR_SG_PROP_SCENARIO_ID, 4 }; pkt.scenario = scenario_id;

	pkt.cont_param = (struct ar_param_data){ AR_GPR_APM_IID, AR_APM_PARAM_CONTAINER_CFG, 64, 0 };
	pkt.num_cont = 1; pkt.cont_id = cont_id; pkt.cont_num_prop = 4;
	pkt.c_p1 = (struct ar_prop_data){ AR_CONT_PROP_CAPABILITY_LIST, 8 }; pkt.num_caps = 1; pkt.cap_id = AR_CONTAINER_CAP_ID_GC;
	pkt.c_p2 = (struct ar_prop_data){ AR_CONT_PROP_GRAPH_POS, 4 };       pkt.graph_pos = graph_pos;
	pkt.c_p3 = (struct ar_prop_data){ AR_CONT_PROP_STACK_SIZE, 4 };      pkt.stack_sz = 8192;
	pkt.c_p4 = (struct ar_prop_data){ AR_CONT_PROP_PROC_DOMAIN, 4 };     pkt.proc_dom = AR_PROC_DOMAIN_ADSP;

	pkt.ml_param = (struct ar_param_data){ AR_GPR_APM_IID, AR_APM_PARAM_MODULE_LIST, 40, 0 };
	pkt.num_ml = 1; pkt.ml_sg_id = sg_id; pkt.ml_cont_id = cont_id; pkt.ml_num_mod = 3;
	pkt.m0_id = m0_id; pkt.m0_iid = m0_iid;
	pkt.m1_id = m1_id; pkt.m1_iid = m1_iid;
	pkt.m2_id = m2_id; pkt.m2_iid = m2_iid;

	pkt.mp_param = (struct ar_param_data){ AR_GPR_APM_IID, AR_APM_PARAM_MODULE_PROP, 80, 0 };
	pkt.num_mp = 3;
	pkt.mp0_iid = m0_iid; pkt.mp0_nprop = 1; pkt.mp0_p = (struct ar_prop_data){ AR_MOD_PROP_PORT_INFO, 8 }; pkt.mp0_ip = m0_ip; pkt.mp0_op = m0_op;
	pkt.mp1_iid = m1_iid; pkt.mp1_nprop = 1; pkt.mp1_p = (struct ar_prop_data){ AR_MOD_PROP_PORT_INFO, 8 }; pkt.mp1_ip = m1_ip; pkt.mp1_op = m1_op;
	pkt.mp2_iid = m2_iid; pkt.mp2_nprop = 1; pkt.mp2_p = (struct ar_prop_data){ AR_MOD_PROP_PORT_INFO, 8 }; pkt.mp2_ip = m2_ip; pkt.mp2_op = m2_op;

	pkt.mc_param = (struct ar_param_data){ AR_GPR_APM_IID, AR_APM_PARAM_MODULE_CONN, 56, 0 };
	pkt.num_conn = 3;
	pkt.c0_s = l0_src; pkt.c0_sp = 1; pkt.c0_d = l0_dst; pkt.c0_dp = 2;
	pkt.c1_s = l1_src; pkt.c1_sp = 1; pkt.c1_d = l1_dst; pkt.c1_dp = 2;
	pkt.c2_s = l2_src; pkt.c2_sp = 1; pkt.c2_d = l2_dst; pkt.c2_dp = 2;

	sent = hakios_adsp_gpr(src_port, AR_GPR_APM_IID, 0, AR_APM_CMD_GRAPH_OPEN, &pkt, sizeof(pkt), 1000, &ans);
	if (ans_out != NULL) {
		*ans_out = ans;
	}
	return sent && ar_gpr_ok(&ans, 0);
}

/* Configure PCM_DEC / PCM_CNV / PCM_ENC output format (PARAM_ID_PCM_OUTPUT_FORMAT_CFG = 0x08001008). */
struct ar_pcm_out_block {
	struct ar_param_data param;
	uint32_t data_format, fmt_id, payload_size;
	uint16_t bit_width, alignment, bits_per_sample, q_factor, endianness, interleaving, reserved, num_channels;
	uint8_t channel_map[4];
} __attribute__((packed));

static inline void
ar_fill_pcm_out(struct ar_pcm_out_block *b, uint32_t iid, uint16_t bits, uint16_t channels, uint16_t interleaving)
{
	bzero(b, sizeof(*b));
	b->param.module_iid = iid;
	b->param.param_id = AR_APM_PARAM_PCM_OUTPUT;
	b->param.param_size = (uint32_t)(sizeof(*b) - sizeof(b->param));
	b->data_format = 1;
	b->fmt_id = AR_MEDIA_FMT_ID_PCM;
	b->payload_size = (16u + channels + 3u) & ~3u;
	b->bit_width = bits;
	b->alignment = 1;
	b->bits_per_sample = bits;
	b->q_factor = (uint16_t)(bits - 1u);
	b->endianness = 1;
	b->interleaving = interleaving;
	b->reserved = 0;
	b->num_channels = channels;
	for (uint16_t i = 0; i < channels && i < 4; i++) {
		b->channel_map[i] = (uint8_t)(i + 1u);
	}
}

/* Send PARAM_ID_MEDIA_FORMAT (0x0800100C) directly to WR_SHMEM endpoint instance ID (not APM). */
static inline bool
ar_apm_config_wr_shmem_ex(uint32_t src_port, uint32_t wr_iid, uint32_t rate, uint16_t bits, uint16_t channels,
    struct hakios_apr_answer *ans_out)
{
	struct {
		struct ar_cmd_header hdr;
		struct ar_param_data param;
		uint32_t data_format, fmt_id, payload_size;
		uint32_t sample_rate;
		uint16_t bit_width, alignment, bits_per_sample, q_factor, endianness, num_channels;
		uint8_t channel_map[4];
	} __attribute__((packed)) pkt;
	struct hakios_apr_answer ans;
	bool sent;

	bzero(&pkt, sizeof(pkt));
	bzero(&ans, sizeof(ans));
	pkt.hdr.payload_size = sizeof(pkt) - sizeof(pkt.hdr);
	pkt.param.module_iid = wr_iid;
	pkt.param.param_id = AR_APM_PARAM_MEDIA_FORMAT;
	pkt.param.param_size = sizeof(pkt) - sizeof(pkt.hdr) - sizeof(pkt.param); /* 32 B, 8-aligned */
	pkt.data_format = 1;
	pkt.fmt_id = AR_MEDIA_FMT_ID_PCM;
	pkt.payload_size = pkt.param.param_size + sizeof(pkt.param) - 12u; /* matches Sheng: body + 16 - 12 */
	pkt.sample_rate = rate;
	pkt.bit_width = bits;
	pkt.alignment = 1;
	pkt.bits_per_sample = bits;
	pkt.q_factor = (uint16_t)(bits - 1u);
	pkt.endianness = 1;
	pkt.num_channels = channels;
	for (uint16_t i = 0; i < channels && i < 4; i++) {
		pkt.channel_map[i] = (uint8_t)(i + 1u);
	}
	sent = hakios_adsp_gpr(src_port, wr_iid, 0, AR_APM_CMD_SET_CFG, &pkt, sizeof(pkt), 1000, &ans);
	if (ans_out != NULL) {
		*ans_out = ans;
	}
	return sent && ar_gpr_ok(&ans, 0);
}

/* Open a 1-subgraph, 1-container, 2-module linear AudioReach graph: mod0 (out port 1) -> mod1 (in port dst_in_port).
 * Wire layout matches verified SPF implementations (nx789j-hakios-ios26 hakios_dada_audio.c & UniXNU Sm8550AudioReach.c):
 *   - 4-byte property values (no per-property pad; each param padded to 8 bytes with unpadded param_size)
 *   - SG perf_mode = 2 (LOW_LATENCY)
 *   - Container capability = 0x0B001001 (GENERIC), stack = 8192, proc_domain = 2 (ADSP). */
static inline bool
ar_apm_graph_open_2mod_ex(uint32_t src_port, uint32_t sg_id, uint32_t direction, uint32_t scenario_id, uint32_t cont_id,
    uint32_t mod0_id, uint32_t mod0_iid, uint32_t mod0_max_ip, uint32_t mod0_max_op,
    uint32_t mod1_id, uint32_t mod1_iid, uint32_t mod1_max_ip, uint32_t mod1_max_op, uint32_t dst_in_port,
    struct hakios_apr_answer *ans_out)
{
	struct {
		struct ar_cmd_header hdr;
		/* 1. SubGraph config: body = 4 + 8 + 3*12 = 48 (8-aligned) */
		struct ar_param_data sg_param;
		uint32_t num_sg;
		uint32_t sg_id, sg_num_prop;
		struct ar_prop_data sg_p1; uint32_t perf_mode;
		struct ar_prop_data sg_p2; uint32_t direction;
		struct ar_prop_data sg_p3; uint32_t scenario;
		/* 2. Container config: body = 4 + 8 + 16 + 3*12 = 64 (8-aligned) */
		struct ar_param_data cont_param;
		uint32_t num_cont;
		uint32_t cont_id, cont_num_prop;
		struct ar_prop_data c_p1; uint32_t num_caps, cap_id;
		struct ar_prop_data c_p2; uint32_t graph_pos;
		struct ar_prop_data c_p3; uint32_t stack_sz;
		struct ar_prop_data c_p4; uint32_t proc_dom;
		/* 3. Module list: body = 4 + 12 + 2*8 = 32 (8-aligned) */
		struct ar_param_data ml_param;
		uint32_t num_ml;
		uint32_t ml_sg_id, ml_cont_id, ml_num_mod;
		uint32_t m0_id, m0_iid;
		uint32_t m1_id, m1_iid;
		/* 4. Module properties: body = 4 + 2*24 = 52; +4 pad to 56 */
		struct ar_param_data mp_param;
		uint32_t num_mp;
		uint32_t mp0_iid, mp0_nprop; struct ar_prop_data mp0_p; uint32_t mp0_ip, mp0_op;
		uint32_t mp1_iid, mp1_nprop; struct ar_prop_data mp1_p; uint32_t mp1_ip, mp1_op;
		uint32_t mp_pad;
		/* 5. Module connections: body = 4 + 16 = 20; +4 pad to 24 */
		struct ar_param_data mc_param;
		uint32_t num_conn;
		uint32_t c_src_iid, c_src_op, c_dst_iid, c_dst_ip;
		uint32_t mc_pad;
	} __attribute__((packed)) pkt;
	struct hakios_apr_answer ans;
	bool sent;

	bzero(&pkt, sizeof(pkt));
	bzero(&ans, sizeof(ans));
	pkt.hdr.payload_size = sizeof(pkt) - sizeof(pkt.hdr);

	/* 1. SubGraph */
	pkt.sg_param.module_iid = AR_GPR_APM_IID;
	pkt.sg_param.param_id = AR_APM_PARAM_SUB_GRAPH_CFG;
	pkt.sg_param.param_size = 48;
	pkt.num_sg = 1;
	pkt.sg_id = sg_id;
	pkt.sg_num_prop = 3;
	pkt.sg_p1 = (struct ar_prop_data){ AR_SG_PROP_PERF_MODE, 4 };   pkt.perf_mode = AR_SG_PERF_LOW_LATENCY;
	pkt.sg_p2 = (struct ar_prop_data){ AR_SG_PROP_DIRECTION, 4 };   pkt.direction = direction;
	pkt.sg_p3 = (struct ar_prop_data){ AR_SG_PROP_SCENARIO_ID, 4 }; pkt.scenario = scenario_id;

	/* 2. Container */
	pkt.cont_param.module_iid = AR_GPR_APM_IID;
	pkt.cont_param.param_id = AR_APM_PARAM_CONTAINER_CFG;
	pkt.cont_param.param_size = 64;
	pkt.num_cont = 1;
	pkt.cont_id = cont_id;
	pkt.cont_num_prop = 4;
	pkt.c_p1 = (struct ar_prop_data){ AR_CONT_PROP_CAPABILITY_LIST, 8 }; pkt.num_caps = 1; pkt.cap_id = AR_CONTAINER_CAP_ID_GC;
	pkt.c_p2 = (struct ar_prop_data){ AR_CONT_PROP_GRAPH_POS, 4 };       pkt.graph_pos = (scenario_id == 2) ? 4u : 1u; /* GLOBAL_DEV / STREAM */
	pkt.c_p3 = (struct ar_prop_data){ AR_CONT_PROP_STACK_SIZE, 4 };      pkt.stack_sz = 8192;
	pkt.c_p4 = (struct ar_prop_data){ AR_CONT_PROP_PROC_DOMAIN, 4 };     pkt.proc_dom = AR_PROC_DOMAIN_ADSP;

	/* 3. Module list */
	pkt.ml_param.module_iid = AR_GPR_APM_IID;
	pkt.ml_param.param_id = AR_APM_PARAM_MODULE_LIST;
	pkt.ml_param.param_size = 32;
	pkt.num_ml = 1;
	pkt.ml_sg_id = sg_id;
	pkt.ml_cont_id = cont_id;
	pkt.ml_num_mod = 2;
	pkt.m0_id = mod0_id; pkt.m0_iid = mod0_iid;
	pkt.m1_id = mod1_id; pkt.m1_iid = mod1_iid;

	/* 4. Module properties (8-byte aligned param_size per Sheng/Caihong/Tb710fu/Fuxi) */
	pkt.mp_param.module_iid = AR_GPR_APM_IID;
	pkt.mp_param.param_id = AR_APM_PARAM_MODULE_PROP;
	pkt.mp_param.param_size = 56;
	pkt.num_mp = 2;
	pkt.mp0_iid = mod0_iid; pkt.mp0_nprop = 1;
	pkt.mp0_p = (struct ar_prop_data){ AR_MOD_PROP_PORT_INFO, 8 }; pkt.mp0_ip = mod0_max_ip; pkt.mp0_op = mod0_max_op;
	pkt.mp1_iid = mod1_iid; pkt.mp1_nprop = 1;
	pkt.mp1_p = (struct ar_prop_data){ AR_MOD_PROP_PORT_INFO, 8 }; pkt.mp1_ip = mod1_max_ip; pkt.mp1_op = mod1_max_op;

	/* 5. Module connections (8-byte aligned param_size) */
	pkt.mc_param.module_iid = AR_GPR_APM_IID;
	pkt.mc_param.param_id = AR_APM_PARAM_MODULE_CONN;
	pkt.mc_param.param_size = 24;
	pkt.num_conn = 1;
	pkt.c_src_iid = mod0_iid; pkt.c_src_op = 1;
	pkt.c_dst_iid = mod1_iid; pkt.c_dst_ip = dst_in_port;

	sent = hakios_adsp_gpr(src_port, AR_GPR_APM_IID, 0, AR_APM_CMD_GRAPH_OPEN, &pkt, sizeof(pkt), 1000, &ans);
	if (ans_out != NULL) {
		*ans_out = ans;
	}
	return sent && ar_gpr_ok(&ans, 0);
}

static inline bool
ar_apm_graph_open_2mod(uint32_t src_port, uint32_t sg_id, uint32_t direction, uint32_t scenario_id, uint32_t cont_id,
    uint32_t mod0_id, uint32_t mod0_iid, uint32_t mod0_max_ip, uint32_t mod0_max_op,
    uint32_t mod1_id, uint32_t mod1_iid, uint32_t mod1_max_ip, uint32_t mod1_max_op, uint32_t dst_in_port)
{
	return ar_apm_graph_open_2mod_ex(src_port, sg_id, direction, scenario_id, cont_id,
	    mod0_id, mod0_iid, mod0_max_ip, mod0_max_op,
	    mod1_id, mod1_iid, mod1_max_ip, mod1_max_op, dst_in_port, NULL);
}

#endif /* _HAKIOS_AUDIOREACH_H_ */
