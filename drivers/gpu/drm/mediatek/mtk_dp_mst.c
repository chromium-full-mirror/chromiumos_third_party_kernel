// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2024 MediaTek Inc.
 */

#include <drm/display/drm_dp_helper.h>
#include <drm/display/drm_dp_mst_helper.h>
#include <drm/display/drm_dsc.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_crtc.h>
#include <drm/drm_crtc_helper.h>
#include <drm/drm_edid.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_modes.h>
#include <drm/drm_print.h>
#include <linux/bitops.h>
#include <linux/interrupt.h>
#include <linux/debugfs.h>
#include <linux/seq_file.h>

#include <video/videomode.h>

#include "mtk_dp_mst.h"
#include "mtk_dp_v2.h"
#include "mtk_dp_reg_v2.h"
#include "mtk_dp_hdcp1x.h"
#include "mtk_dp_hdcp2.h"

#define DPTX_DPCD_TRANS_BYTES_MAX	16

static void mtk_dp_mst_hal_enc_enable(struct mtk_dp *mtk_dp, const enum dp_encoder_id id,
				const u8 enable)
{
	u32 reg_offset_enc = DP_REG_OFFSET(id);
	u8 lane_num;

	/*
	 * encoder to MST Tx must set 4lane, set 2. Without MST the encoder
	 * goes back to the lane count of the trained link: link training
	 * programmed it before MST overrode it here, and nothing writes it
	 * again until the next training.
	 */
	lane_num = enable ? 2 : mtk_dp->training_info.link_lane_count >> 1;
	WRITE_BYTE_MASK(mtk_dp, (REG_3000_DP_ENCODER0_P0 + reg_offset_enc),
			lane_num << LANE_NUM_DP_ENCODER0_P0_FLDMASK_POS,
			LANE_NUM_DP_ENCODER0_P0_FLDMASK);

	WRITE_BYTE_MASK(mtk_dp, (REG_3308_DP_ENCODER1_P0 + reg_offset_enc),
			((enable > 0) ? 0x01 : 0x00) << DP_MST_EN_DP_ENCODER1_P0_FLDMASK_POS,
			DP_MST_EN_DP_ENCODER1_P0_FLDMASK);

	/* mixer_sdp & enhanced_frame should be disable in MST mode*/
	WRITE_4BYTE_MASK(mtk_dp, (REG_3030_DP_ENCODER0_P0 + reg_offset_enc),
			((enable == 0) ? 0x01 : 0x00) << MIXER_SDP_EN_DP_ENCODER0_P0_FLDMASK_POS,
			MIXER_SDP_EN_DP_ENCODER0_P0_FLDMASK);
	WRITE_BYTE_MASK(mtk_dp, (REG_3000_DP_ENCODER0_P0 + reg_offset_enc),
			((enable == 0) ? 0x01 : 0x00)
			<< ENHANCED_FRAME_EN_DP_ENCODER0_P0_FLDMASK_POS,
			ENHANCED_FRAME_EN_DP_ENCODER0_P0_FLDMASK);
}

static void mtk_dp_mst_hal_mst_enable(struct mtk_dp *mtk_dp, const u8 enable)
{
	WRITE_BYTE_MASK(mtk_dp, REG_3808_DP_MST_DPTX,
			((enable > 0) ? 0x01 : 0x00) << MST_EN_TX_DP_MST_DPTX_FLDMASK_POS,
			MST_EN_TX_DP_MST_DPTX_FLDMASK);

	/* disable HDCP ECF bypass */
	WRITE_BYTE_MASK(mtk_dp, REG_3888_DP_MST_DPTX,
			((enable == 0) ? 0x01 : 0x00),
			HDCP_ECF_BYPASS_DP_MST_DPTX_FLDMASK);
}

static void mtk_dp_mst_hal_trans_enable(struct mtk_dp *mtk_dp, const bool enable)
{
	u32 port_mux = enable ? 0x04 : 0x00;
	u32 value = 0x0;

	if (mtk_dp->dp_ready && enable != 0x0)
		value = 0x1;

	/* enable need wait training lock otherwise TPS4 training fail */
	WRITE_4BYTE_MASK(mtk_dp, REG_3480_DP_TRANS_P0,
			 value << MST_EN_DP_TRANS_P0_FLDMASK_POS,
			 MST_EN_DP_TRANS_P0_FLDMASK);

	/* PRE_MISC_PORT_MUX: 4 = MST mode */
	WRITE_4BYTE_MASK(mtk_dp, REG_3400_DP_TRANS_P0,
			 (0 << PRE_MISC_LANE0_MUX_DP_TRANS_P0_FLDMASK_POS) |
			 (1 << PRE_MISC_LANE1_MUX_DP_TRANS_P0_FLDMASK_POS) |
			 (2 << PRE_MISC_LANE2_MUX_DP_TRANS_P0_FLDMASK_POS) |
			 (3 << PRE_MISC_LANE3_MUX_DP_TRANS_P0_FLDMASK_POS) |
			 (port_mux << PRE_MISC_PORT_MUX_DP_TRANS_P0_FLDMASK_POS),
			 PRE_MISC_LANE0_MUX_DP_TRANS_P0_FLDMASK |
			 PRE_MISC_LANE1_MUX_DP_TRANS_P0_FLDMASK |
			 PRE_MISC_LANE2_MUX_DP_TRANS_P0_FLDMASK |
			 PRE_MISC_LANE3_MUX_DP_TRANS_P0_FLDMASK |
			 PRE_MISC_PORT_MUX_DP_TRANS_P0_FLDMASK);
}

static void mtk_dp_mst_hal_tx_enable(struct mtk_dp *mtk_dp, const u8 enable)
{
	enum dp_encoder_id id;

	drm_dbg_kms(mtk_dp->drm_dev, "[DPTX] MST hal tx enable %d\n", enable);
	for (id = 0; id < DP_ENCODER_NUM; id++)
		mtk_dp_mst_hal_enc_enable(mtk_dp, id, enable);

	mtk_dp_mst_hal_mst_enable(mtk_dp, enable);
	mtk_dp_mst_hal_trans_enable(mtk_dp, enable);
}

static void mtk_dp_mst_hal_tx_init(struct mtk_dp *mtk_dp)
{
	u32 reg_offset_enc;
	enum dp_encoder_id id = DP_ENCODER_NUM;

	for (id = 0; id < DP_ENCODER_NUM; id++) {
		reg_offset_enc = DP_REG_OFFSET(id);

		WRITE_BYTE_MASK(mtk_dp, (REG_3308_DP_ENCODER1_P0 + reg_offset_enc),
				(1 << MST_RESET_SW_DP_ENCODER1_P0_FLDMASK_POS) |
				(1 << MST_SDP_FIFO_RST_DP_ENCODER1_P0_FLDMASK_POS),
				(MST_RESET_SW_DP_ENCODER1_P0_FLDMASK) |
				(MST_SDP_FIFO_RST_DP_ENCODER1_P0_FLDMASK));

		fsleep(20);

		WRITE_BYTE_MASK(mtk_dp, (REG_3308_DP_ENCODER1_P0 + reg_offset_enc), 0x0,
				(MST_RESET_SW_DP_ENCODER1_P0_FLDMASK) |
				(MST_SDP_FIFO_RST_DP_ENCODER1_P0_FLDMASK));
	}

	WRITE_2BYTE_MASK(mtk_dp, REG_3800_DP_MST_DPTX, BIT(15), BIT(15));
	WRITE_2BYTE_MASK(mtk_dp, REG_3894_DP_MST_DPTX,
			 (1 << RST_MST_FIFO_WPTR_DP_MST_DPTX_FLDMASK_POS) |
			 (1 << RST_MST_FIFO_RPTR_DP_MST_DPTX_FLDMASK_POS),
			 RST_MST_FIFO_WPTR_DP_MST_DPTX_FLDMASK |
			 RST_MST_FIFO_RPTR_DP_MST_DPTX_FLDMASK);
	fsleep(1000);
	WRITE_2BYTE_MASK(mtk_dp, REG_3800_DP_MST_DPTX, 0x0, BIT(15));
	WRITE_2BYTE_MASK(mtk_dp, REG_3894_DP_MST_DPTX, 0x0,
			 RST_MST_FIFO_WPTR_DP_MST_DPTX_FLDMASK |
			 RST_MST_FIFO_RPTR_DP_MST_DPTX_FLDMASK);
	WRITE_2BYTE(mtk_dp, REG_3898_DP_MST_DPTX, 0x4321);

	if (id >= 4)
		dev_err(mtk_dp->dev, "[DPTX] Should add reg_mst_source_sel configurations\n");

	/* early enable mst when we know the primary branch support MST*/
	mtk_dp_mst_hal_mst_enable(mtk_dp, true);
}

static void mtk_dp_mst_hal_mst_config(struct mtk_dp *mtk_dp)
{
	/* This function is executed after link training done */
	enum dp_lane_count lane_count = mtk_dp->training_info.link_lane_count;

	if (!mtk_dp->dp_ready) {
		dev_err(mtk_dp->dev, "[DPTX] Un-expected training state %d while setting mst lane count\n",
			mtk_dp->dp_ready);
	}

	WRITE_BYTE_MASK(mtk_dp, REG_3808_DP_MST_DPTX,
			(lane_count >> 1) << LANE_NUM_TX_DP_MST_DPTX_FLDMASK_POS,
			LANE_NUM_TX_DP_MST_DPTX_FLDMASK);
	WRITE_4BYTE_MASK(mtk_dp, REG_3884_DP_MST_DPTX, 0x0,
			 HDCP_ECF_FIFO_OV_DP_MST_DPTX_FLDMASK); /* Disable HDCP bypass */
}

static void mtk_dp_mst_hal_set_mtp_size(struct mtk_dp *mtk_dp, const enum dp_encoder_id id,
				const u8 num_slots)
{
	u16 num_slot_enc;
	u32 reg_offset_enc = DP_REG_OFFSET(id);

	switch (mtk_dp->training_info.link_lane_count) {
	case DP_4LANE:
		num_slot_enc = num_slots;
		break;
	case DP_2LANE:
		num_slot_enc = num_slots >> 1;
		break;
	case DP_1LANE:
		num_slot_enc = num_slots >> 2;
		break;
	default:
		num_slot_enc = num_slots;
		dev_err(mtk_dp->dev, "[DPTX] Unknown lane count %d\n",
			mtk_dp->training_info.link_lane_count);
		break;
	}

	/* update slots number */
	WRITE_2BYTE_MASK(mtk_dp, (REG_3310_DP_ENCODER1_P0 + reg_offset_enc),
			 num_slot_enc << MST_TIME_SLOT_DP_ENCODER1_P0_FLDMASK_POS,
			 MST_TIME_SLOT_DP_ENCODER1_P0_FLDMASK);
}

static void mtk_dp_mst_hal_set_timeslot(struct mtk_dp *mtk_dp, const enum dp_encoder_id id,
				const u16 start_slot, const u16 end_slot, const u32 vcpi)
{
	u32 slot, addr;

	if (vcpi > DP_ENCODER_NUM)
		dev_err(mtk_dp->dev, "[DPTX] Un-expected vcpi%d", vcpi);

	for (slot = start_slot; slot < end_slot; slot++) {
		addr = REG_38A8_DP_MST_DPTX + ((slot >> 1) << 2);
		if (slot % 2)	/* odd slots */
			WRITE_2BYTE_MASK(mtk_dp, addr,
					 vcpi << VC_PAYLOAD_TIMESLOT_1_DP_MST_DPTX_FLDMASK_POS,
					 VC_PAYLOAD_TIMESLOT_1_DP_MST_DPTX_FLDMASK);
		else		/* even slots */
			WRITE_2BYTE_MASK(mtk_dp, addr,
					 vcpi << VC_PAYLOAD_TIMESLOT_0_DP_MST_DPTX_FLDMASK_POS,
					 VC_PAYLOAD_TIMESLOT_0_DP_MST_DPTX_FLDMASK);
	}
}

static void mtk_dp_mst_hal_set_id_buf(struct mtk_dp *mtk_dp, const enum dp_encoder_id id,
				const u32 vcpi)
{
	/* overwrite ID buffer define */
	if (id % 2)	/* encoder 1/3/... */
		WRITE_2BYTE_MASK(mtk_dp, (REG_3854_DP_MST_DPTX + ((id >> 1) << 2)),
				 vcpi << ID_BUF_2_OV_DP_MST_DPTX_FLDMASK_POS,
				 ID_BUF_2_OV_DP_MST_DPTX_FLDMASK);
	else			/* encoder 0/2... */
		WRITE_2BYTE_MASK(mtk_dp, (REG_3854_DP_MST_DPTX + ((id >> 1) << 2)),
				 vcpi << ID_BUF_1_OV_DP_MST_DPTX_FLDMASK_POS,
				 ID_BUF_1_OV_DP_MST_DPTX_FLDMASK);
}

static void mtk_dp_mst_hal_clear_id_buf(struct mtk_dp *mtk_dp)
{
	WRITE_2BYTE(mtk_dp, REG_3854_DP_MST_DPTX, 0x0);
	WRITE_2BYTE(mtk_dp, REG_3858_DP_MST_DPTX, 0x0);
	WRITE_2BYTE(mtk_dp, REG_385C_DP_MST_DPTX, 0x0);
	WRITE_2BYTE(mtk_dp, REG_3860_DP_MST_DPTX, 0x0);
}

static void mtk_dp_mst_hal_reset_payload(struct mtk_dp *mtk_dp)
{
	u32 id, i;
	u32 reg_offset_enc;

	mtk_dp_mst_hal_clear_id_buf(mtk_dp);

	for (id = 0; id < DP_ENCODER_NUM; id++) {
		reg_offset_enc = DP_REG_OFFSET(id);

		/* update slots number */
		WRITE_2BYTE_MASK(mtk_dp, (REG_3310_DP_ENCODER1_P0 + reg_offset_enc),
				 0x00 << MST_TIME_SLOT_DP_ENCODER1_P0_FLDMASK_POS,
				 MST_TIME_SLOT_DP_ENCODER1_P0_FLDMASK);
	}

	/* update corresponding vcpi */
	for (i = 0; i < 32; i++)
		WRITE_2BYTE_MASK(mtk_dp, (REG_38A8_DP_MST_DPTX + (i << 2)), 0x00,
				 VC_PAYLOAD_TIMESLOT_0_DP_MST_DPTX_FLDMASK |
				 VC_PAYLOAD_TIMESLOT_1_DP_MST_DPTX_FLDMASK);

	for (i = 0; i < 4; i++)
		WRITE_2BYTE_MASK(mtk_dp, REG_3984_DP_MST_DPTX  + (i << 2),
				 0x0, HDCP_TIMESLOT_MST_TX_0_DP_MST_DPTX_FLDMASK);
}

static void mtk_dp_mst_hal_vcp_table_update(struct mtk_dp *mtk_dp)
{
	/* update TX ID buffer */
	WRITE_2BYTE_MASK(mtk_dp, REG_3868_DP_MST_DPTX,
			 1 << UPDATE_ID_BUF_TX_TRIG_DP_MST_DPTX_FLDMASK_POS,
			 UPDATE_ID_BUF_TX_TRIG_DP_MST_DPTX_FLDMASK);

	drm_dbg_kms(mtk_dp->drm_dev, "[DPTX] Update VC payload id table\n");

	/* trigger to update VC payload table */
	WRITE_BYTE_MASK(mtk_dp, REG_3980_DP_MST_DPTX,
			1 << VC_PAYLOAD_TABLE_TX_UPDATE_DP_MST_DPTX_FLDMASK_POS,
			VC_PAYLOAD_TABLE_TX_UPDATE_DP_MST_DPTX_FLDMASK);
}

static void mtk_dp_mst_hal_stream_enable(struct mtk_dp *mtk_dp, int encoder_id)
{
	/* reg_dp_mst_en */
	WRITE_BYTE_MASK(mtk_dp, (REG_3308_DP_ENCODER1_P0 + DP_REG_OFFSET(encoder_id)),
			1 << DP_MST_EN_DP_ENCODER1_P0_FLDMASK_POS,
			DP_MST_EN_DP_ENCODER1_P0_FLDMASK);

	WRITE_BYTE_MASK(mtk_dp, REG_3930_DP_MST_DPTX, BIT(encoder_id), BIT(encoder_id));
	drm_dbg_kms(mtk_dp->drm_dev, "[DPTX] MST enable, REG(0x%x, 0x%x)\n",
		    READ_BYTE(mtk_dp, REG_3308_DP_ENCODER1_P0 + DP_REG_OFFSET(encoder_id)),
		    READ_BYTE(mtk_dp, REG_3930_DP_MST_DPTX));
}

static void mtk_dp_mst_hal_stream_disable(struct mtk_dp *mtk_dp, int encoder_id)
{
	WRITE_BYTE_MASK(mtk_dp, REG_3930_DP_MST_DPTX, 0, BIT(encoder_id));
	drm_dbg_kms(mtk_dp->drm_dev, "[DPTX] MST stream[%d] disable, REG(0x3930, 0x%x)\n",
		    encoder_id, READ_BYTE(mtk_dp, REG_3930_DP_MST_DPTX));
}

static void mtk_dp_mst_hal_trigger_act(struct mtk_dp *mtk_dp)
{
	if (mtk_dp->training_info.link_rate < DP_LINK_RATE_UHBR10) {
		/* trigger VCPF */
		WRITE_BYTE_MASK(mtk_dp, REG_3894_DP_MST_DPTX,
				(0x1 << RST_MST_FIFO_WPTR_DP_MST_DPTX_FLDMASK_POS) |
				(0x1 << RST_MST_FIFO_RPTR_DP_MST_DPTX_FLDMASK_POS),
				RST_MST_FIFO_WPTR_DP_MST_DPTX_FLDMASK |
				RST_MST_FIFO_RPTR_DP_MST_DPTX_FLDMASK);

		/* write one trigger */
		WRITE_BYTE_MASK(mtk_dp, REG_3980_DP_MST_DPTX,
				0x1 << ACT_TRIGGER_MST_TX_DP_MST_DPTX_FLDMASK_POS,
				ACT_TRIGGER_MST_TX_DP_MST_DPTX_FLDMASK);

		fsleep(10);

		/* trigger VCPF */
		WRITE_BYTE_MASK(mtk_dp, REG_3894_DP_MST_DPTX, 0,
				RST_MST_FIFO_WPTR_DP_MST_DPTX_FLDMASK |
				RST_MST_FIFO_RPTR_DP_MST_DPTX_FLDMASK);
	}
}

static void mtk_dp_mst_hal_hdcp_enable(struct mtk_dp *mtk_dp, const bool enable)
{
	WRITE_BYTE_MASK(mtk_dp, REG_3980_DP_MST_DPTX,
			((enable > 0) ? 0x01 : 0x00)
			<< ENCRYPTION_EN_MST_TX_DP_MST_DPTX_FLDMASK_POS,
			ENCRYPTION_EN_MST_TX_DP_MST_DPTX_FLDMASK);
}

static void mtk_dp_mst_hal_hdcp_set_timeslot(
				struct mtk_dp *mtk_dp, const u16 start_slot, const u16 end_slot)
{
	u32 hdcp_bitmap_upper = 0x0;
	u32 hdcp_bitmap_lower = 0x0;

	hdcp_bitmap_lower = GENMASK_ULL(end_slot, start_slot) & GENMASK(31, 0);
	hdcp_bitmap_upper = (GENMASK_ULL(end_slot, start_slot) & GENMASK_ULL(63, 32)) >> 32;

	WRITE_2BYTE_MASK(mtk_dp, REG_3984_DP_MST_DPTX, hdcp_bitmap_lower,
			 hdcp_bitmap_lower & HDCP_TIMESLOT_MST_TX_0_DP_MST_DPTX_FLDMASK);
	WRITE_2BYTE_MASK(mtk_dp, REG_3988_DP_MST_DPTX, hdcp_bitmap_lower >> 16,
			 (hdcp_bitmap_lower >> 16) & HDCP_TIMESLOT_MST_TX_1_DP_MST_DPTX_FLDMASK);
	WRITE_2BYTE_MASK(mtk_dp, REG_398C_DP_MST_DPTX, hdcp_bitmap_upper,
			 hdcp_bitmap_upper & HDCP_TIMESLOT_MST_TX_2_DP_MST_DPTX_FLDMASK);
	WRITE_2BYTE_MASK(mtk_dp, REG_3990_DP_MST_DPTX, hdcp_bitmap_upper >> 16,
			 (hdcp_bitmap_upper >> 16) & HDCP_TIMESLOT_MST_TX_3_DP_MST_DPTX_FLDMASK);

	/*reg_trig_hdcp_timeslot, WO*/
	WRITE_BYTE_MASK(mtk_dp, REG_3984_DP_MST_DPTX, 0, BIT(0));
	WRITE_2BYTE_MASK(mtk_dp, REG_3980_DP_MST_DPTX,
			 1 << TRIG_HDCP_TIMESLOT_MST_TX_DP_MST_DPTX_FLDMASK_POS,
			 TRIG_HDCP_TIMESLOT_MST_TX_DP_MST_DPTX_FLDMASK);
}

static void mtk_dp_mst_hal_hdcp_trigger_act(struct mtk_dp *mtk_dp)
{
	if (mtk_dp->training_info.link_rate < DP_LINK_RATE_UHBR10) {
		WRITE_BYTE_MASK(mtk_dp, REG_3980_DP_MST_DPTX,
				0x1 << TRIG_HDCP_TIMESLOT_MST_TX_DP_MST_DPTX_FLDMASK_POS,
				TRIG_HDCP_TIMESLOT_MST_TX_DP_MST_DPTX_FLDMASK);
	}
}

static void mtk_dp_mst_drv_video_mute_all(struct mtk_dp *mtk_dp)
{
	enum dp_encoder_id id;

	for (id = 0; id < DP_ENCODER_NUM; id++)
		mtk_dp_video_mute_v2(mtk_dp, id, true);
}

static void mtk_dp_mst_drv_audio_mute_all(struct mtk_dp *mtk_dp)
{
	enum dp_encoder_id id;

	for (id = 0; id < DP_ENCODER_NUM; id++)
		mtk_dp_audio_mute_v2(mtk_dp, id, true);
}

static void mtk_dp_mst_drv_stream_enable(struct mtk_dp *mtk_dp, int encoder_id)
{
	int ch, fs, len;

	if (encoder_id < 0 || encoder_id >= DP_ENCODER_NUM) {
		dev_err(mtk_dp->dev, "[DPTX] fail, encoder id error\n");
		return;
	}

	ch = mtk_dp->info[encoder_id].audio_cur_cfg.channels;
	fs = mtk_dp->info[encoder_id].audio_cur_cfg.sample_rate;
	len = mtk_dp->info[encoder_id].audio_cur_cfg.word_length_bits;

	mtk_dp_mst_hal_stream_enable(mtk_dp, encoder_id);

	mtk_dp_video_mute_v2(mtk_dp, encoder_id, true);
	mtk_dp_video_enable_v2(mtk_dp, encoder_id);
	mtk_dp_video_mute_v2(mtk_dp, encoder_id, false);

	drm_dbg_kms(mtk_dp->drm_dev, "[DPTX] [%d] ch:%d, fs:%d, len:%d\n", encoder_id, ch, fs, len);

	mtk_dp->audio_enable = mtk_dp_parse_audio_cap_v2(mtk_dp,
		&mtk_dp->info[encoder_id].audio_cur_cfg);

	if (mtk_dp->audio_enable) {
		mtk_dp_audio_mute_v2(mtk_dp, encoder_id, true);
		mtk_dp_audio_pg_enable_v2(mtk_dp, encoder_id, ch, fs, false);
		mtk_dp_audio_config_v2(mtk_dp, encoder_id);
		mtk_dp_audio_mute_v2(mtk_dp, encoder_id, false);

	} else {
		mtk_dp_audio_mute_v2(mtk_dp, encoder_id, true);
	}
}

static bool mtk_dp_mst_drv_first_stream_enable(struct mtk_dp *mtk_dp)
{
	struct drm_connector_list_iter conn_iter;
	struct drm_connector *connector;
	bool first = true;

	if (mtk_dp->sst_con && mtk_dp->sst_con->video_enable)
		return false;

	drm_connector_list_iter_begin(mtk_dp->drm_dev, &conn_iter);
	drm_for_each_connector_iter(connector, &conn_iter) {
		if (mtk_dp_mst_is_mst_con(mtk_dp, connector) &&
		    container_of(connector, struct mtk_dp_con, connector)->video_enable) {
			first = false;
			break;
		}
	}
	drm_connector_list_iter_end(&conn_iter);

	return first;
}

static void mtk_dp_mst_drv_update_vcp_table(struct mtk_dp *mtk_dp,
					    struct drm_atomic_state *state,
					    struct mtk_dp_con *mtk_con)
{
	int encoder_id = mtk_con->encoder_id;
	u16 start_slot, end_slot;
	struct drm_dp_mst_atomic_payload *payload;
	struct drm_dp_mst_topology_state *mst_state;

	mst_state = drm_atomic_get_new_mst_topology_state(state, &mtk_dp->mgr);
	if (IS_ERR_OR_NULL(mst_state)) {
		dev_err(mtk_dp->dev, "[DPTX] fail to get new MST topology state!\n");
		return;
	}

	if (mtk_dp_mst_drv_first_stream_enable(mtk_dp))
		mtk_dp_mst_hal_reset_payload(mtk_dp);

	drm_dbg_kms(mtk_dp->drm_dev, "[DPTX] connector[%s]\n", mtk_con->connector.name);

	payload = drm_atomic_get_mst_payload_state(mst_state, mtk_con->port);
	if (IS_ERR_OR_NULL(payload)) {
		dev_err(mtk_dp->dev, "[DPTX] fail to get mst payload state!\n");
		return;
	}

	start_slot = payload->vc_start_slot;
	end_slot = start_slot + payload->time_slots;

	mtk_dp_mst_hal_set_mtp_size(mtk_dp, encoder_id, payload->time_slots);

	drm_dbg_kms(mtk_dp->drm_dev,
		    "[DPTX] Start allocate VCPI %d, start slot %d, end slot %d\n",
		    payload->vcpi, start_slot, end_slot - 1);
	/* reg_vc_payload_timeslot */
	if (payload->vcpi < 1 || payload->vcpi > DP_ENCODER_NUM) {
		dev_err(mtk_dp->dev, "[DPTX] Invalid VCPI, vcpi %d\n", payload->vcpi);
	} else if ((start_slot > 64) || (end_slot > 64)) {
		dev_err(mtk_dp->dev, "[DPTX] Invalid slot region, start_slot %d, end_slot %d\n",
			start_slot, end_slot);
	} else {
		mtk_dp_mst_hal_set_timeslot(mtk_dp, encoder_id,
					    start_slot, end_slot, payload->vcpi);
		mtk_dp_mst_hal_set_id_buf(mtk_dp, encoder_id, payload->vcpi);
	}

	mtk_dp_mst_hal_vcp_table_update(mtk_dp);
}

static int mtk_dp_mst_drv_get_fec_status(struct mtk_dp *mtk_dp)
{
	int ret;
	u8 status;

	ret = drm_dp_dpcd_readb(&mtk_dp->aux, DP_FEC_STATUS, &status);
	if (ret < 0)
		return ret;

	return status;
}

static void mtk_dp_mst_drv_wait_fec_detected(struct mtk_dp *mtk_dp, bool enabled)
{
	int mask = enabled ? DP_FEC_DECODE_EN_DETECTED : DP_FEC_DECODE_DIS_DETECTED;
	int status;
	int err;

	if (!drm_dp_sink_supports_fec(mtk_dp->sst_con->fec_cap))
		return;

	mtk_dp_fec_enable_v2(mtk_dp);

	err = readx_poll_timeout(mtk_dp_mst_drv_get_fec_status, mtk_dp, status,
				 status & mask || status < 0,
				 10000, 200000);

	if (!err && status >= 0)
		return;

	if (err == -ETIMEDOUT)
		dev_err(mtk_dp->dev, "[DPTX] Timeout detected, FEC:%s\n",
			str_enabled_disabled(enabled));
	else
		dev_err(mtk_dp->dev, "[DPTX] fail to read FEC detected status:%d\n", status);
}

/* Re-probe topology only when link parameters change. */
static void mtk_dp_mst_reprobe_topology(struct mtk_dp *mtk_dp)
{
	if (mtk_dp->mst_probed_rate == mtk_dp->training_info.link_rate &&
	    mtk_dp->mst_probed_lane_count == mtk_dp->training_info.link_lane_count)
		return;

	drm_dp_mst_topology_queue_probe(&mtk_dp->mgr);

	mtk_dp->mst_probed_rate = mtk_dp->training_info.link_rate;
	mtk_dp->mst_probed_lane_count = mtk_dp->training_info.link_lane_count;
}

static int mtk_dp_mst_drv_update_payload(struct mtk_dp *mtk_dp,
					 struct drm_atomic_state *state,
					 struct mtk_dp_con *mtk_con)
{
	struct drm_dp_mst_topology_state *mst_state;
	bool first_stream = mtk_dp_mst_drv_first_stream_enable(mtk_dp);
	int end_slot, i, ret, start_slot;
	struct drm_dp_mst_atomic_payload *payload;

	drm_dbg_kms(mtk_dp->drm_dev, "[DPTX] first_stream:%d\n", first_stream);

	if (first_stream) {
		if (mtk_dp->rx_cap[DP_DPCD_REV] >= 0x11) {
			for (i = 0; i < 3; i++) {
				ret = drm_dp_dpcd_writeb(&mtk_dp->aux,
						DP_SET_POWER, DP_SET_POWER_D0);
				if (ret == 1)
					break;
				fsleep(1000);
			}

			if (ret != 1)
				dev_err(mtk_dp->dev, "[DPTX] Set power to DP_SET_POWER_D0 failed\n");
		}
	}

	drm_dp_send_power_updown_phy(&mtk_dp->mgr, mtk_con->port, true);

	/*
	 * Set DSC passthrough/decompression before payload allocation.
	 * Some hubs require these flags before they'll accept the payload.
	 * mtk_dp_sink_dsc_enable_v2() in video_config handles ref-counting
	 * and won't re-write if already set.
	 */
	if (mtk_dp->dsc_enable[mtk_con->encoder_id] &&
	    drm_dp_sink_supports_dsc(mtk_con->dsc_dpcd)) {
		if (mtk_con->port->passthrough_aux)
			mtk_dp_set_dsc_decompression_flag_v2(mtk_con->port->passthrough_aux,
							     DP_DSC_PASSTHROUGH_EN, true);
		if (mtk_con->dsc_aux)
			mtk_dp_set_dsc_decompression_flag_v2(mtk_con->dsc_aux,
							     DP_DECOMPRESSION_EN, true);
		drm_dbg_kms(mtk_dp->drm_dev,
			    "[DPTX] %s: DSC flags set before payload (passthrough:%d)\n",
			    __func__, !!mtk_con->port->passthrough_aux);
	}

	if (first_stream)
		mtk_dp_mst_reprobe_topology(mtk_dp);

	mst_state = drm_atomic_get_new_mst_topology_state(state, &mtk_dp->mgr);
	if (IS_ERR_OR_NULL(mst_state)) {
		dev_err(mtk_dp->dev, "[DPTX] %s: fail to get new MST state\n", __func__);
		return -ENOENT;
	}

	payload = drm_atomic_get_mst_payload_state(mst_state, mtk_con->port);
	if (IS_ERR_OR_NULL(payload)) {
		dev_err(mtk_dp->dev, "[DPTX] %s: fail to get MST payload state\n", __func__);
		return -ENOENT;
	}

	ret = drm_dp_add_payload_part1(&mtk_dp->mgr, mst_state, payload);
	/*
	 * part1 accounts the payload in mgr->payload_count and
	 * mgr->next_start_slot before it can fail, so it must be paired with
	 * drm_dp_remove_payload_part2() even when video is never enabled.
	 */
	mtk_con->payload_added = true;
	if (ret < 0) {
		dev_err(mtk_dp->dev, "[DPTX] fail to add payload part1! ret:%d\n", ret);
		return ret;
	}

	/* vc_start_slot is signed and only valid within the allocated slot range. */
	start_slot = payload->vc_start_slot;
	end_slot = start_slot + payload->time_slots;
	if (payload->time_slots <= 0 || start_slot < mst_state->start_slot ||
	    end_slot > mst_state->start_slot + mst_state->total_avail_slots) {
		dev_err(mtk_dp->dev,
			"[DPTX] invalid payload slots: vcpi %d start %d slots %d (cursor %u, count %u)\n",
			payload->vcpi, start_slot, payload->time_slots,
			mtk_dp->mgr.next_start_slot, mtk_dp->mgr.payload_count);
		return -ERANGE;
	}

	mtk_dp_mst_hal_trigger_act(mtk_dp);
	ret = drm_dp_check_act_status(&mtk_dp->mgr);
	if (ret != 0) {
		dev_err(mtk_dp->dev, "[DPTX] fail to check act status! ret:%d\n", ret);
		return ret < 0 ? ret : -EIO;
	}

	if (first_stream)
		mtk_dp_mst_drv_wait_fec_detected(mtk_dp, true);

	ret = drm_dp_add_payload_part2(&mtk_dp->mgr, payload);
	if (ret < 0) {
		dev_err(mtk_dp->dev, "[DPTX] fail to add payload part2! ret:%d\n", ret);
		return ret;
	}

	/* Cache the inclusive HDCP slot range while this payload state is valid. */
	mtk_con->hdcp_start_slot = payload->vc_start_slot;
	mtk_con->hdcp_end_slot = payload->vc_start_slot + payload->time_slots - 1;
	mtk_con->hdcp_slot_valid = true;

	return 0;
}

static int mtk_dp_mst_drv_slots(int pbn_div, int pbn)
{
	int num_slots;

	num_slots = (pbn / pbn_div) + 1;

	return num_slots;
}

int mtk_dp_mst_drv_find_vcpi_slots(struct mtk_dp *mtk_dp, int pbn_div,
				   const int pbn_allocating, int total_avail_slots)
{
	int slots = 0;

	if (pbn_div <= 0)
		return 0;

	slots = mtk_dp_mst_drv_slots(pbn_div, pbn_allocating);
	if (slots > total_avail_slots) {
		drm_dbg_kms(mtk_dp->drm_dev, "[DPTX] Un-expected slots %d > %d\n",
			    slots, total_avail_slots);
		return 0;
	}

	drm_dbg_kms(mtk_dp->drm_dev, "[DPTX] Slots before fine-tune %d, %d\n",
		    slots, pbn_allocating);

	/*
	 * Hardware Limitations:
	 * 1. Alignment: 1-lane -> multiples of 4, 2-lane -> multiples of 2
	 * 2. Reservation: Extra slots for HW overhead
	 */
	switch (mtk_dp->training_info.link_lane_count) {
	case DP_1LANE:
		slots += (4 - (slots % 4));
		break;
	case DP_2LANE:
		slots += (2 - (slots % 2));
		break;
	case DP_4LANE:
		slots++;
		break;
	}

	if (slots > total_avail_slots) {
		drm_dbg_kms(mtk_dp->drm_dev, "[DPTX] abnormal slots %d > %d\n",
			    slots, total_avail_slots);
		return 0;
	}

	drm_dbg_kms(mtk_dp->drm_dev, "[DPTX] Slots after fine-tune %d\n", slots);
	return slots;
}

int mtk_dp_mst_drv_calculate_pbn(struct mtk_dp *mtk_dp,
		struct drm_display_mode *mode, u8 bpp, bool dsc)
{
	u32 pixel_clock;
	u32 need_pbn;

	if (dsc)
		pixel_clock = mtk_dp_dsc_cal_clock_v2(mode);
	else
		pixel_clock = mode->clock;

	need_pbn = drm_dp_calc_pbn_mode(pixel_clock, bpp << 4);

	drm_dbg_kms(mtk_dp->drm_dev, "[DPTX] bpp %d, pixel_clock %d, need_pbn:%d, dsc:%d\n",
		    bpp, pixel_clock, need_pbn, dsc);

	return need_pbn;
}

static void mtk_dp_mst_drv_configure_stream(struct mtk_dp *mtk_dp,
					    struct drm_atomic_state *state,
					    struct mtk_dp_con *mtk_con)
{
	mtk_dp_mst_drv_stream_enable(mtk_dp, mtk_con->encoder_id);

	mtk_dp_mst_drv_update_vcp_table(mtk_dp, state, mtk_con);
}

static bool mtk_dp_mst_drv_restore_stream(struct mtk_dp *mtk_dp,
						  struct drm_atomic_state *state,
						  struct mtk_dp_con *mtk_con)
{
	struct drm_dp_mst_topology_state *mst_state;
	struct drm_dp_mst_atomic_payload *payload;
	struct drm_display_mode *mode = &mtk_con->committed_mode;
	enum dp_encoder_id id = mtk_con->encoder_id;

	lockdep_assert_held(&mtk_dp->mst_mutex);

	if (!mtk_con->committed_mode_valid)
		return false;

	mst_state = drm_atomic_get_new_mst_topology_state(state, &mtk_dp->mgr);
	if (IS_ERR_OR_NULL(mst_state))
		return false;

	payload = drm_atomic_get_mst_payload_state(mst_state, mtk_con->port);
	if (IS_ERR_OR_NULL(payload) || payload->delete || !payload->pbn)
		return false;

	/* Atomic checks also run for candidate modes and can overwrite these caches. */
	drm_mode_copy(&mtk_dp->mode[id], mode);

	mtk_dp->dsc_enable[id] = payload->dsc_enabled;
	mtk_dp->info[id].format = DP_PIXELFORMAT_RGB;
	mtk_dp->info[id].depth = DP_COLOR_DEPTH_8BIT;
	if (mtk_dp->dsc_enable[id])
		mtk_dp_dsc_check_prepare_v2(mtk_dp, id);

	drm_dbg_kms(mtk_dp->drm_dev,
		    "[DPTX] restore stream[%d] committed %dx%d@%d clk:%d dsc:%d payload_pbn:%d\n",
		    id, mode->hdisplay, mode->vdisplay, drm_mode_vrefresh(mode),
		    mode->clock, mtk_dp->dsc_enable[id], payload->pbn);

	return true;
}

static void mtk_dp_mst_drv_start(struct mtk_dp *mtk_dp, struct drm_atomic_state *state,
				 struct mtk_dp_con *mtk_con)
{
	int ret;

	if (!mtk_dp_mst_drv_restore_stream(mtk_dp, state, mtk_con)) {
		dev_err(mtk_dp->dev,
			"[DPTX] no committed stream state for encoder %d\n",
			mtk_con->encoder_id);
		return;
	}

	/* update payload, after update vcpi */
	ret = mtk_dp_mst_drv_update_payload(mtk_dp, state, mtk_con);
	if (ret) {
		dev_err(mtk_dp->dev,
			"[DPTX] payload allocation failed (%d), skipping video enable\n", ret);
		return;
	}

	/* configure vcpi for DPTX HW*/
	mtk_dp_mst_drv_configure_stream(mtk_dp, state, mtk_con);

	mtk_con->video_enable = true;
}

static void mtk_dp_mst_drv_stop(struct mtk_dp *mtk_dp,
				 struct drm_atomic_state *state, struct mtk_dp_con *mtk_con,
				 bool mst_active)
{
	struct drm_dp_mst_topology_state *old_mst_state;
	struct drm_dp_mst_topology_state *new_mst_state;
	const struct drm_dp_mst_atomic_payload *old_payload;
	struct drm_dp_mst_atomic_payload *new_payload;
	int ret;

	drm_dbg_kms(mtk_dp->drm_dev, "[DPTX] MST stop\n");

	new_mst_state = drm_atomic_get_new_mst_topology_state(state, &mtk_dp->mgr);
	if (IS_ERR_OR_NULL(new_mst_state)) {
		dev_err(mtk_dp->dev, "[DPTX] fail to get new mst state!\n");
		goto end;
	}

	new_payload = drm_atomic_get_mst_payload_state(new_mst_state, mtk_con->port);
	if (IS_ERR_OR_NULL(new_payload)) {
		dev_err(mtk_dp->dev, "[DPTX] fail to get new mst payload state!\n");
		goto end;
	}

	drm_dp_remove_payload_part1(&mtk_dp->mgr, new_mst_state, new_payload);

	mtk_dp_mst_hal_trigger_act(mtk_dp);

	/*
	 * Only an MST sink acknowledges ACT. With the hub gone the AUX read
	 * fails and drm_dp_check_act_status() returns at once, but an SST sink
	 * that replaced it answers without ever setting DP_PAYLOAD_ACT_HANDLED,
	 * so the poll would run for its full 3 s per stream. Skip only the
	 * poll: the trigger also resets the MST FIFO pointers, and part1 expects
	 * an ACT before part2.
	 */
	if (mst_active) {
		ret = drm_dp_check_act_status(&mtk_dp->mgr);
		if (ret != 0)
			dev_err(mtk_dp->dev, "[DPTX] fail to check act status!");
	}

	old_mst_state = drm_atomic_get_old_mst_topology_state(state, &mtk_dp->mgr);
	if (IS_ERR_OR_NULL(old_mst_state)) {
		dev_err(mtk_dp->dev, "[DPTX] fail to get old mst state!\n");
		goto end;
	}

	old_payload = drm_atomic_get_mst_payload_state(old_mst_state, mtk_con->port);
	if (IS_ERR_OR_NULL(old_payload)) {
		dev_err(mtk_dp->dev, "[DPTX] fail to get old mst payload state!\n");
		goto end;
	}

	drm_dp_remove_payload_part2(&mtk_dp->mgr, new_mst_state, old_payload, new_payload);
	mtk_con->payload_added = false;

end:
	drm_dp_send_power_updown_phy(&mtk_dp->mgr, mtk_con->port, false);

	mtk_dp_video_disable_v2(mtk_dp, mtk_con->encoder_id, mtk_con);
	mtk_dp_mst_hal_stream_disable(mtk_dp, mtk_con->encoder_id);

	mtk_con->video_enable = false;
	mtk_con->hdcp_slot_valid = false;
}

static void
mtk_dp_mst_drv_fill_timeslot_info(struct mtk_dp *mtk_dp,
				  struct drm_dp_mst_topology_state *mst_state)
{
	int lane_count = mtk_dp->training_info.link_lane_count;
	int link_rate = mtk_dp->training_info.link_rate * 27000;
	u8 link_coding;

	mst_state->pbn_div = drm_dp_get_vc_payload_bw(&mtk_dp->mgr, link_rate, lane_count);
	link_coding = mtk_dp->training_info.link_rate >= DP_LINK_RATE_UHBR10 ?
		DP_CAP_ANSI_128B132B : DP_CAP_ANSI_8B10B;
	drm_dp_mst_update_slots(mst_state, link_coding);
}

static void mtk_dp_mst_drv_prepare_internal(struct mtk_dp *mtk_dp, bool set_mst,
					    bool update_slots)
{
	struct drm_dp_mst_topology_state *mst_state;
	enum dp_encoder_id id;

	guard(mutex)(&mtk_dp->mst_mutex);

	if (mtk_dp->mst_start)
		return;

	drm_dbg_kms(mtk_dp->drm_dev, "[DPTX] MST prepare\n");

	for (id = 0; id < DP_ENCODER_NUM; id++) {
		mtk_dp->info[id].format = DP_PIXELFORMAT_RGB;
		mtk_dp->info[id].depth = DP_COLOR_DEPTH_8BIT;
	}

	mtk_dp_mst_drv_video_mute_all(mtk_dp);
	mtk_dp_mst_drv_audio_mute_all(mtk_dp);

	mtk_dp_mst_hal_tx_init(mtk_dp);

	if (set_mst)
		drm_dp_mst_topology_mgr_set_mst(&mtk_dp->mgr, true);

	if (update_slots) {
		mst_state = to_drm_dp_mst_topology_state(mtk_dp->mgr.base.state);
		if (IS_ERR_OR_NULL(mst_state)) {
			dev_err(mtk_dp->dev, "[DPTX] fail to get mst topology state!\n");
			return;
		}

		mtk_dp_mst_drv_fill_timeslot_info(mtk_dp, mst_state);
	}

	mtk_dp_mst_hal_tx_enable(mtk_dp, true);
	mtk_dp_mst_hal_mst_config(mtk_dp);

	/* Detect link changes that require a fresh topology probe. */
	mtk_dp->mst_probed_rate = mtk_dp->training_info.link_rate;
	mtk_dp->mst_probed_lane_count = mtk_dp->training_info.link_lane_count;

	mtk_dp->mst_start = true;
}

void mtk_dp_mst_drv_prepare(struct mtk_dp *mtk_dp)
{
	mtk_dp_mst_drv_prepare_internal(mtk_dp, true, true);
}

void mtk_dp_mst_drv_resume(struct mtk_dp *mtk_dp)
{
	mtk_dp_mst_drv_prepare_internal(mtk_dp, false, false);
}

void mtk_dp_mst_drv_update_timeslot_info(struct mtk_dp *mtk_dp)
{
	struct drm_dp_mst_topology_state *mst_state;

	guard(mutex)(&mtk_dp->mst_mutex);

	mst_state = to_drm_dp_mst_topology_state(mtk_dp->mgr.base.state);
	if (IS_ERR_OR_NULL(mst_state)) {
		dev_err(mtk_dp->dev, "[DPTX] fail to get mst topology state!\n");
		return;
	}

	mtk_dp_mst_drv_fill_timeslot_info(mtk_dp, mst_state);
}

static void mtk_dp_mst_drv_unprepare_internal(struct mtk_dp *mtk_dp, bool disable_mst)
{
	guard(mutex)(&mtk_dp->mst_mutex);

	if (!mtk_dp->mst_start)
		return;

	drm_dbg_kms(mtk_dp->drm_dev, "[DPTX] MST unprepare\n");

	mtk_dp_mst_drv_video_mute_all(mtk_dp);
	mtk_dp_mst_drv_audio_mute_all(mtk_dp);

	mtk_dp_mst_hal_tx_enable(mtk_dp, false);
	mtk_dp_mst_hal_hdcp_enable(mtk_dp, false);
	mtk_dp->mst_probed_rate = 0;
	mtk_dp->mst_probed_lane_count = 0;

	if (disable_mst)
		drm_dp_mst_topology_mgr_set_mst(&mtk_dp->mgr, false);

	mtk_dp->mst_start = false;
}

void mtk_dp_mst_drv_unprepare(struct mtk_dp *mtk_dp)
{
	mtk_dp_mst_drv_unprepare_internal(mtk_dp, true);
}

void mtk_dp_mst_drv_suspend(struct mtk_dp *mtk_dp)
{
	mtk_dp_mst_drv_unprepare_internal(mtk_dp, false);
}

static void mtk_dp_mst_drv_calc_link_bw(struct mtk_dp *mtk_dp,
					fixed20_12 *pbn_div,
					int *total_avail_slots)
{
	int lane_count = mtk_dp->training_info.link_lane_count;
	int link_rate = mtk_dp->training_info.link_rate * 27000;

	*pbn_div = drm_dp_get_vc_payload_bw(&mtk_dp->mgr, link_rate, lane_count);
	*total_avail_slots = mtk_dp->training_info.link_rate >= DP_LINK_RATE_UHBR10 ? 64 : 63;
}

static enum drm_mode_status mtk_dp_mst_drv_check_mode(struct mtk_dp *mtk_dp,
						      struct mtk_dp_con *mtk_con,
						      struct drm_display_mode *mode,
						      int bpp, bool *dsc,
						      struct drm_dp_mst_topology_state *mst_state)
{
	fixed20_12 pbn_div;
	int total_avail_slots;
	int slots = 0;
	int need_pbn = 0;
	int valid_pbn = 0;
	int total_pbn;
	int pbn_allocated;
	enum drm_mode_status ret = MODE_CLOCK_HIGH;

	if ((mtk_dp->data->max_hdisplay != 0 && mode->hdisplay > mtk_dp->data->max_hdisplay) ||
	    (mtk_dp->data->max_vdisplay != 0 && mode->vdisplay > mtk_dp->data->max_vdisplay) ||
	    (mode->htotal - mode->hdisplay < mtk_dp->data->min_hblanking))
		return MODE_BAD;

	/* This is for temporarily removing the timing. */
	if (mode->hdisplay < mtk_dp->data->min_hdisplay ||
	    mode->vdisplay < mtk_dp->data->min_vdisplay)
		return MODE_BAD;

	if (!mtk_dp_timing_alignment_valid(mtk_dp, mode))
		return MODE_BAD;

	if (mst_state && mst_state->pbn_div.full) {
		pbn_div = mst_state->pbn_div;
		total_avail_slots = mst_state->total_avail_slots;
	} else {
		mtk_dp_mst_drv_calc_link_bw(mtk_dp, &pbn_div, &total_avail_slots);
	}

	*dsc = false;
	total_pbn = dfixed_trunc(pbn_div) * total_avail_slots;
	/*
	 * A branch can report full_pbn as zero before its port capabilities have
	 * been read. Use the trained link capacity in that case; otherwise honor
	 * the branch's per-port limit as well as the upstream link limit.
	 */
	if (mtk_con->port->full_pbn > 0)
		valid_pbn = min(total_pbn, (int)mtk_con->port->full_pbn);
	else
		valid_pbn = total_pbn;

	if (valid_pbn <= 0)
		return ret;

	need_pbn = mtk_dp_mst_drv_calculate_pbn(mtk_dp, mode, bpp, false);
	slots = mtk_dp_mst_drv_find_vcpi_slots(mtk_dp, dfixed_trunc(pbn_div),
					       need_pbn, total_avail_slots);
	pbn_allocated = slots * dfixed_trunc(pbn_div);
	if (slots && pbn_allocated <= valid_pbn) {
		*dsc = false;
		ret = MODE_OK;
		goto end;
	}

	if (mtk_dp->data->dsc_support &&
	    mtk_con->dsc_aux &&
	    drm_dp_sink_supports_fec(mtk_con->fec_cap) &&
	    drm_dp_sink_supports_dsc(mtk_con->dsc_dpcd)) {
		/* DSC only support RGB 8bit now */
		need_pbn = mtk_dp_mst_drv_calculate_pbn(mtk_dp, mode,
			mtk_dp_color_get_bpp_v2(DP_PIXELFORMAT_RGB, DP_COLOR_DEPTH_8BIT), true);
		slots = mtk_dp_mst_drv_find_vcpi_slots(mtk_dp, dfixed_trunc(pbn_div),
					       need_pbn, total_avail_slots);

		/* compressed stream must fit the first hop and the branch port. */
		pbn_allocated = slots * dfixed_trunc(pbn_div);
		if (!slots || pbn_allocated > valid_pbn)
			goto end;

		if (mtk_con->dsc_aux == &mtk_con->port->aux) {
			/* sink decompresses -> branch->sink is compressed, no 2nd-hop check */
			*dsc = true;
			ret = MODE_OK;
		} else {
			/*
			 * upstream decompresses -> branch->sink is uncompressed,
			 * must fit port->full_pbn
			 */
			int need_pbn_uncomp = mtk_dp_mst_drv_calculate_pbn(mtk_dp, mode,
									   bpp, false);

			if (need_pbn_uncomp <= (int)mtk_con->port->full_pbn) {
				*dsc = true;
				ret = MODE_OK;
			}
		}
	}

end:
	drm_dbg_kms(mtk_dp->drm_dev,
		    "[DPTX] %s: connector[%s] %dx%d@%d pbn_div:%d slots:%d dsc:%d ret:%d "
		    "port_full:%d dsc_aux=%s\n",
		    __func__, mtk_con->connector.name, mode->hdisplay, mode->vdisplay,
		    drm_mode_vrefresh(mode), dfixed_trunc(pbn_div), slots, *dsc, ret,
		    mtk_con->port->full_pbn,
		    mtk_con->dsc_aux ?
		    (mtk_con->dsc_aux == &mtk_con->port->aux ?
		    "endpoint" : "upstream") : "NULL");

	return ret;
}

static bool mtk_dp_mst_drv_detect_dsc_hblank_expansion_quirk(const struct mtk_dp_con *mtk_con)
{
	struct drm_dp_aux *aux = mtk_con->dsc_aux;
	struct drm_dp_desc desc;
	u8 dpcd[DP_RECEIVER_CAP_SIZE];

	memset(dpcd, 0, sizeof(dpcd));

	if (!aux)
		return false;

	if (drm_dp_mst_port_is_logical(mtk_con->port)) {
		aux = drm_dp_mst_aux_for_parent(mtk_con->port);
		if (!aux)
			aux = &mtk_con->mtk_dp->aux;
	}

	if (drm_dp_read_dpcd_caps(aux, dpcd) < 0)
		return false;

	if (drm_dp_read_desc(aux, &desc, drm_dp_is_branch(dpcd)) < 0)
		return false;

	if (!drm_dp_has_quirk(&desc, DP_DPCD_QUIRK_HBLANK_EXPANSION_REQUIRES_DSC))
		return false;

	if (!drm_dp_128b132b_supported(dpcd) &&
		!(dpcd[DP_RECEIVE_PORT_0_CAP_0] & DP_HBLANK_EXPANSION_CAPABLE))
		return false;

	drm_dbg_kms(mtk_con->mtk_dp->drm_dev, "[DPTX] DSC HBLANK expansion quirk detected\n");

	return true;
}

static void mtk_dp_mst_drv_read_port_dsc_caps(struct mtk_dp *mtk_dp, struct mtk_dp_con *connector)
{
	u8 dpcd_caps[DP_RECEIVER_CAP_SIZE];
	memset(dpcd_caps, 0, sizeof(dpcd_caps));

	if (!connector->dsc_aux)
		return;

	if (drm_dp_read_dpcd_caps(connector->dsc_aux, dpcd_caps) < 0)
		return;

	if (dpcd_caps[DP_DPCD_REV] < DP_DPCD_REV_14)
		return;

	memset(connector->dsc_dpcd, 0, sizeof(connector->dsc_dpcd));
	connector->fec_cap = 0;

	if (drm_dp_dpcd_read(connector->dsc_aux, DP_DSC_SUPPORT, connector->dsc_dpcd,
		DP_DSC_RECEIVER_CAP_SIZE) < 0) {
		dev_err(mtk_dp->dev, "[DPTX] fail to read DSC DPCD 0x%x\n",
			DP_DSC_SUPPORT);
		return;
	}
	drm_dbg_kms(mtk_dp->drm_dev, "[DPTX] DSC DPCD: %*ph\n",
		    DP_DSC_RECEIVER_CAP_SIZE, connector->dsc_dpcd);

	if (drm_dp_dpcd_readb(connector->dsc_aux, DP_FEC_CAPABILITY,
		&connector->fec_cap) < 0) {
		dev_err(mtk_dp->dev, "[DPTX] fail to read FEC DPCD\n");
		return;
	}
	drm_dbg_kms(mtk_dp->drm_dev, "[DPTX] FEC cap:0x%x\n", connector->fec_cap);
}

void mtk_dp_mst_drv_set_hdcp_setting(struct mtk_dp *mtk_dp)
{
	struct drm_connector_list_iter conn_iter;
	struct drm_connector *connector;
	u16 start_slot, end_slot;

	/* Serialize against commits that update cached payload slots. */
	guard(mutex)(&mtk_dp->mst_mutex);

	mtk_dp_mst_hal_hdcp_enable(mtk_dp, true);

	drm_connector_list_iter_begin(mtk_dp->drm_dev, &conn_iter);
	drm_for_each_connector_iter(connector, &conn_iter) {
		struct mtk_dp_con *mtk_con;

		if (!mtk_dp_mst_is_mst_con(mtk_dp, connector))
			continue;

		mtk_con = container_of(connector, struct mtk_dp_con, connector);
		if (!mst_con_with_encoder(mtk_con) || !mtk_con->video_enable)
			continue;

		if (!mtk_con->hdcp_slot_valid) {
			dev_err(mtk_dp->dev,
				"[DPTX] connector[%s] is enabled without cached HDCP slots\n",
				connector->name);
			continue;
		}

		start_slot = mtk_con->hdcp_start_slot;
		end_slot = mtk_con->hdcp_end_slot;

		/* reg_vc_payload_timeslot uses inclusive indices 0..63. */
		if (start_slot > 63 || end_slot > 63 || start_slot > end_slot)
			dev_err(mtk_dp->dev,
				"[DPTX] Invalid slot region, start_slot %d, end_slot %d\n",
				start_slot, end_slot);
		else
			mtk_dp_mst_hal_hdcp_set_timeslot(mtk_dp, start_slot, end_slot);
	}
	drm_connector_list_iter_end(&conn_iter);

	mtk_dp_mst_hal_hdcp_trigger_act(mtk_dp);
}

static void mtk_dp_mst_dump_stream_info(struct mtk_dp *mtk_dp, enum dp_encoder_id id,
					struct mtk_dp_con *mtk_con,
					const char *func, int line)
{
	struct drm_dp_mst_topology_state *mst_state;
	int pbn_div;
	int pbn, slots;
	u8 bpp;

	if (!drm_debug_enabled(DRM_UT_KMS))
		return;

	bpp = mtk_dp_color_get_bpp_v2(DP_PIXELFORMAT_RGB, DP_COLOR_DEPTH_8BIT);
	mst_state = to_drm_dp_mst_topology_state(mtk_dp->mgr.base.state);
	pbn_div = dfixed_trunc(mst_state->pbn_div);
	pbn = mtk_dp_mst_drv_calculate_pbn(mtk_dp, &mtk_dp->mode[id], bpp,
					   mtk_dp->dsc_enable[id]);
	slots = mtk_dp_mst_drv_find_vcpi_slots(mtk_dp, pbn_div, pbn,
					       mst_state->total_avail_slots);

	drm_dbg_kms(mtk_dp->drm_dev,
		    "[DPTX][%s][%d] encoder:%d connector[%s] mode:%dx%d@%d dsc:%d clk:%d pbn:%d slots:%d\n",
		    func, line, id, mtk_con->connector.name,
		    mtk_dp->mode[id].hdisplay, mtk_dp->mode[id].vdisplay,
		    drm_mode_vrefresh(&mtk_dp->mode[id]), mtk_dp->dsc_enable[id],
		    mtk_dp->mode[id].clock, pbn, slots);
}

void mtk_dp_mst_atomic_disable(struct mtk_dp *mtk_dp, enum dp_encoder_id id,
			       struct drm_atomic_state *state)
{
	struct drm_connector_list_iter target_iter, conn_iter;
	struct drm_connector *connector;
	struct mtk_dp_con *target, *mtk_con;
	bool need_hdcp = false;
	bool mst_active;

	guard(mutex)(&mtk_dp->mst_mutex);

	mst_active = mtk_dp->training_info.cable_plug_in && mtk_dp->mgr.mst_state;

	/* Keep the iterator open to hold @target's connector reference. */
	drm_connector_list_iter_begin(mtk_dp->drm_dev, &target_iter);
	target = mtk_dp_mst_con_find(mtk_dp, &target_iter, id);
	if (!target || !target->port)
		goto out;

	/* A later enable in this commit caches the new mode again. */
	target->committed_mode_valid = false;

	drm_dbg_kms(mtk_dp->drm_dev, "[DPTX] bridge[%d] MST disable", id);
	mtk_dp_mst_dump_stream_info(mtk_dp, id, target,
				    __func__, __LINE__);

	drm_connector_list_iter_begin(mtk_dp->drm_dev, &conn_iter);
	drm_for_each_connector_iter(connector, &conn_iter) {
		if (!mtk_dp_mst_is_mst_con(mtk_dp, connector))
			continue;

		mtk_con = container_of(connector, struct mtk_dp_con, connector);
		mtk_con->mst_restart = false;
		if (mtk_con != target && !mst_active)
			continue;

		/*
		 * A stream whose part1 ran but which never came up is stopped
		 * only as the target. As a peer it would go through part2 with
		 * delete == false and lose payload_added, and its own later
		 * disable, the one with delete == true that drops the port
		 * reference, would then skip it.
		 */
		if (mst_con_with_encoder(mtk_con) && mtk_con->port &&
		    (mtk_con->video_enable ||
		     (mtk_con == target && mtk_con->payload_added))) {
			/* Only restart streams that were actually up. */
			mtk_con->mst_restart = mtk_con->video_enable && mtk_con != target;
			mtk_dp_mst_drv_stop(mtk_dp, state, mtk_con, mst_active);
		}
	}
	drm_connector_list_iter_end(&conn_iter);

	/*
	 * In a multi-channel enabled scenario, if one of the
	 * channels is disabled, the slot positions of the other
	 * channels may change. At this point, a restart of
	 * the other channels is required to make the necessary
	 * adjustments to the hardware.
	 */
	if (mst_active) {
		struct drm_dp_mst_topology_state *mst_state;
		struct drm_dp_mst_atomic_payload *payload;

		mst_state = drm_atomic_get_new_mst_topology_state(state, &mtk_dp->mgr);

		drm_connector_list_iter_begin(mtk_dp->drm_dev, &conn_iter);
		drm_for_each_connector_iter(connector, &conn_iter) {
			if (!mtk_dp_mst_is_mst_con(mtk_dp, connector))
				continue;

			mtk_con = container_of(connector, struct mtk_dp_con, connector);
			if (!mst_con_with_encoder(mtk_con) || !mtk_con->port ||
			    !mtk_con->mst_restart)
				continue;

			/* Do not restart a peer that this same commit is deleting. */
			if (!IS_ERR_OR_NULL(mst_state)) {
				payload = drm_atomic_get_mst_payload_state(mst_state,
								   mtk_con->port);
				if (!IS_ERR_OR_NULL(payload) && payload->delete)
					continue;
			}

			mtk_dp_mst_drv_start(mtk_dp, state, mtk_con);
		}
		drm_connector_list_iter_end(&conn_iter);
	}

	mtk_dp_audio_update_plugged_status_v2(mtk_dp);

	need_hdcp = mtk_dp_hdcp_need_hdcp(mtk_dp);
	if (!need_hdcp)
		mtk_dp_hdcp_disable(mtk_dp);
	else
		mtk_dp_hdcp_update_value(mtk_dp);
out:
	drm_connector_list_iter_end(&target_iter);
}

void mtk_dp_mst_atomic_enable(struct mtk_dp *mtk_dp, enum dp_encoder_id id,
			      struct drm_atomic_state *state)
{
	struct drm_connector_list_iter conn_iter;
	struct drm_connector_state *conn_state;
	struct drm_crtc_state *crtc_state = NULL;
	struct mtk_dp_con *mtk_con;
	bool started = false;

	guard(mutex)(&mtk_dp->mst_mutex);

	/* Keep the iterator open to hold the connector reference. */
	drm_connector_list_iter_begin(mtk_dp->drm_dev, &conn_iter);
	mtk_con = mtk_dp_mst_con_find(mtk_dp, &conn_iter, id);
	if (!mtk_con || !mtk_con->port)
		goto out;

	drm_dbg_kms(mtk_dp->drm_dev, "[DPTX] bridge[%d] MST enable, connector[%s]\n",
		    id, mtk_con->connector.name);
	mtk_dp_mst_dump_stream_info(mtk_dp, id, mtk_con,
				    __func__, __LINE__);

	if (!mtk_dp->training_info.cable_plug_in || !mtk_dp->dp_ready) {
		dev_err(mtk_dp->dev, "[DPTX] bridge[%d] MST cable_plug_in:%d, dp_ready:%d",
			id, mtk_dp->training_info.cable_plug_in, mtk_dp->dp_ready);
		goto out;
	}

	/* Take the mode from this commit's state, not from crtc->state. */
	conn_state = drm_atomic_get_new_connector_state(state, &mtk_con->connector);
	if (conn_state && conn_state->crtc)
		crtc_state = drm_atomic_get_new_crtc_state(state, conn_state->crtc);
	mtk_con->committed_mode_valid = !!crtc_state;
	if (crtc_state)
		drm_mode_copy(&mtk_con->committed_mode, &crtc_state->adjusted_mode);

	mtk_dp_mst_drv_start(mtk_dp, state, mtk_con);
	started = true;
out:
	drm_connector_list_iter_end(&conn_iter);
	if (!started)
		return;

	mtk_dp_audio_update_plugged_status_v2(mtk_dp);

	drm_dbg_kms(mtk_dp->drm_dev, "[DPTX] bridge[%d] MST content type:%d, content protection:%d",
		    id, mtk_dp->con_state[id].hdcp_content_type,
		    mtk_dp->con_state[id].content_protection);
	if (mtk_dp->con_state[id].content_protection ==
		DRM_MODE_CONTENT_PROTECTION_DESIRED) {
		mtk_dp_hdcp_disable(mtk_dp);
		mtk_dp_hdcp_enable(mtk_dp);
	}
}

int mtk_dp_mst_atomic_check(struct mtk_dp *mtk_dp, enum dp_encoder_id id,
			    struct drm_bridge_state *bridge_state,
			    struct drm_crtc_state *crtc_state,
			    struct drm_connector_state *conn_state)
{
	struct drm_atomic_state *state = crtc_state->state;
	struct drm_dp_mst_topology_state *mst_state;
	struct drm_dp_mst_atomic_payload *payload;
	struct drm_dp_mst_port *port;
	struct mtk_dp_con *mtk_con;
	int pbn_need = 0;
	int pbn_allocated = 0;
	int slot_need = 0;
	int slot_allocated = 0;
	bool dsc = false;
	u8 bpp;
	int ret;

	guard(mutex)(&mtk_dp->mst_mutex);

	if (!conn_state || !conn_state->connector)
		return -EINVAL;

	/* The connector in this atomic commit owns the MST payload for this encoder. */
	mtk_con = container_of(conn_state->connector, struct mtk_dp_con, connector);
	if (mtk_con->dp_mode != DRM_DP_MST || !mtk_con->port) {
		dev_err(mtk_dp->dev,
			"[DPTX] bridge[%d] driven by non-MST connector[%s] while MST is active\n",
			id, conn_state->connector->name);
		return -EINVAL;
	}

	port = mtk_con->port;
	if (!port->connector)
		return 0;
	if (!conn_state->crtc)
		return 0;

	if (mtk_dp->data->mst_encoder_mode_valid) {
		const struct drm_display_mode *mode = &crtc_state->adjusted_mode;

		if (mtk_dp->data->mst_encoder_mode_valid(id, mode) != MODE_OK)
			return -EINVAL;
	}

	mst_state = drm_atomic_get_mst_topology_state(state, &mtk_dp->mgr);
	if (IS_ERR(mst_state)) {
		dev_err(mtk_dp->dev, "[DPTX] fail to get atomic mst topology state!\n");
		return PTR_ERR(mst_state);
	}

	if (!mst_state->pbn_div.full)
		mtk_dp_mst_drv_fill_timeslot_info(mtk_dp, mst_state);

	/* MST streams use RGB 8bpc; probing bus formats does not set live state. */
	mtk_dp->info[id].format = DP_PIXELFORMAT_RGB;
	mtk_dp->info[id].depth = DP_COLOR_DEPTH_8BIT;
	bpp = mtk_dp_color_get_bpp_v2(mtk_dp->info[id].format, mtk_dp->info[id].depth);
	ret = mtk_dp_mst_drv_check_mode(mtk_dp, mtk_con,
					&crtc_state->adjusted_mode, bpp, &dsc, mst_state);
	if (ret != MODE_OK) {
		dev_err(mtk_dp->dev,
			"[DPTX] bridge[%d] mode check failed, status:%d\n", id, ret);
		ret = -EINVAL;
		goto fail;
	}

	if (dsc)
		bpp = mtk_dp_color_get_bpp_v2(DP_PIXELFORMAT_RGB, DP_COLOR_DEPTH_8BIT);

	pbn_need = mtk_dp_mst_drv_calculate_pbn(mtk_dp, &crtc_state->adjusted_mode, bpp, dsc);
	slot_need = mtk_dp_mst_drv_find_vcpi_slots(mtk_dp, dfixed_trunc(mst_state->pbn_div),
						   pbn_need, mst_state->total_avail_slots);
	pbn_allocated = slot_need * dfixed_trunc(mst_state->pbn_div);
	slot_allocated = drm_dp_atomic_find_time_slots(state, &mtk_dp->mgr, port,
						       pbn_allocated);
	if (slot_allocated < 0) {
		dev_err(mtk_dp->dev, "[DPTX] fail to find time slots:%d", slot_allocated);
		ret = slot_allocated;
		goto fail;
	}
	payload = drm_atomic_get_mst_payload_state(mst_state, port);
	if (IS_ERR_OR_NULL(payload)) {
		ret = -EINVAL;
		goto fail;
	}
	payload->dsc_enabled = dsc;

	/* drm_dp_mst_atomic_check() runs once per commit in mtk_atomic_check(). */
	drm_mode_copy(&mtk_dp->mode[id], &crtc_state->adjusted_mode);

	mtk_dp->dsc_enable[id] = dsc;
	if (mtk_dp->dsc_enable[id]) {
		mtk_dp_dsc_check_prepare_v2(mtk_dp, id);
		mtk_dp->prop_dsc_enable[id]->values[0] = 1;
	} else {
		mtk_dp->prop_dsc_enable[id]->values[0] = 0;
	}

	drm_dbg_kms(mtk_dp->drm_dev,
		    "[DPTX] bridge[%d] MST atomic check, color:in[0x%04x] out[0x%04x], bpp:%d, dsc:%d, tt:%d %d, act:%d %d, fps:%d, clk:%d, pbn:%d %d, slot:%d %d\n",
		    id, bridge_state->input_bus_cfg.format, bridge_state->output_bus_cfg.format,
		    bpp, dsc, crtc_state->adjusted_mode.htotal, crtc_state->adjusted_mode.vtotal,
		    crtc_state->adjusted_mode.hdisplay, crtc_state->adjusted_mode.vdisplay,
		    drm_mode_vrefresh(&crtc_state->adjusted_mode), crtc_state->adjusted_mode.clock,
		    pbn_need, pbn_allocated, slot_need, slot_allocated);

	return 0;

fail:
	dev_err(mtk_dp->dev,
		"[DPTX] bridge[%d] MST atomic check fail! bpp:%d, dsc:%d, tt:%d %d, act:%d %d, fps:%d, clk:%d, pbn:%d %d, slot:%d %d\n",
		id, bpp, dsc, crtc_state->adjusted_mode.htotal, crtc_state->adjusted_mode.vtotal,
		crtc_state->adjusted_mode.hdisplay, crtc_state->adjusted_mode.vdisplay,
		drm_mode_vrefresh(&crtc_state->adjusted_mode), crtc_state->adjusted_mode.clock,
		pbn_need, pbn_allocated, slot_need, slot_allocated);

	return ret;
}

#if IS_ENABLED(CONFIG_DEBUG_FS)
static int mtk_dp_mst_hdcp_sink_capability_show(struct seq_file *m, void *data)
{
	struct mtk_dp_con *mtk_con = m->private;
	struct drm_connector *connector = &mtk_con->connector;
	struct mtk_dp *mtk_dp = mtk_con->mtk_dp;
	struct drm_device *drm_dev = connector->dev;
	bool hdcp14, hdcp22;
	int ret;

	ret = drm_modeset_lock_single_interruptible(&drm_dev->mode_config.connection_mutex);
	if (ret)
		return ret;

	if (connector->status != connector_status_connected) {
		ret = -ENODEV;
		goto out;
	}

	seq_printf(m, "%s:%d HDCP version: ", connector->name, connector->base.id);
	mtk_dp_hdcp2x_get_info(&mtk_dp->hdcp_info);
	hdcp22 = mtk_dp->hdcp_info.hdcp2_info.capable;
	mtk_dp_hdcp1x_get_info(&mtk_dp->hdcp_info);
	hdcp14 = mtk_dp->hdcp_info.hdcp1x_info.capable;
	if (hdcp14)
		seq_puts(m, "HDCP1.4 ");
	if (hdcp22)
		seq_puts(m, "HDCP2.2 ");
	if (!hdcp14 && !hdcp22)
		seq_puts(m, "None");

out:
	seq_puts(m, "\n");
	drm_modeset_unlock(&drm_dev->mode_config.connection_mutex);

	return ret;
}
DEFINE_SHOW_ATTRIBUTE(mtk_dp_mst_hdcp_sink_capability);

static int mtk_dp_mst_capability_show(struct seq_file *m, void *data)
{
	struct mtk_dp_con *mtk_con = m->private;
	struct drm_connector *connector = &mtk_con->connector;
	struct mtk_dp *mtk_dp = mtk_con->mtk_dp;
	struct drm_device *drm_dev = connector->dev;
	const char *link_rate;
	int ret;

	ret = drm_modeset_lock_single_interruptible(&drm_dev->mode_config.connection_mutex);
	if (ret)
		return ret;

	seq_printf(m, "%s:%d Capability:\n", connector->name, connector->base.id);

	switch (mtk_dp->training_info.link_rate) {
	case DP_LINK_RATE_RBR:
		link_rate = "RBR (1.62 Gbps)";
		break;
	case DP_LINK_RATE_HBR:
		link_rate = "HBR (2.7 Gbps)";
		break;
	case DP_LINK_RATE_HBR2:
		link_rate = "HBR2 (5.4 Gbps)";
		break;
	case DP_LINK_RATE_HBR3:
		link_rate = "HBR3 (8.1 Gbps)";
		break;
	default:
		link_rate = "None";
		break;
	}

	if (!mtk_dp->training_info.cable_plug_in) {
		seq_puts(m, "Cable: Disconnected\n");
	} else {
		seq_printf(m,
			   "link_rate:%s, lane_count:%u, dsc_enable:%d, link_training: %s\n",
			   link_rate, mtk_dp->training_info.link_lane_count,
			   mtk_dp->dsc_enable[mtk_con->encoder_id],
			   mtk_dp->dp_ready ? "PASSED" : "FAILED");
	}

	drm_modeset_unlock(&drm_dev->mode_config.connection_mutex);

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(mtk_dp_mst_capability);
#endif

static int mtk_dp_mst_connector_late_register(struct drm_connector *connector)
{
	struct mtk_dp_con *mtk_con = container_of(connector, struct mtk_dp_con, connector);
	int ret;

	if (!mtk_con->port)
		return -ENODEV;

	ret = drm_dp_mst_connector_late_register(connector, mtk_con->port);
	if (ret)
		return ret;

#if IS_ENABLED(CONFIG_DEBUG_FS)
	if (connector->connector_type == DRM_MODE_CONNECTOR_DisplayPort &&
	    connector->debugfs_entry) {
		debugfs_create_file("mtk_hdcp_sink_capability", 0444,
				    connector->debugfs_entry, mtk_con,
				    &mtk_dp_mst_hdcp_sink_capability_fops);
		debugfs_create_file("mtk_dp_capability", 0444,
				    connector->debugfs_entry, mtk_con,
				    &mtk_dp_mst_capability_fops);
	}
#endif

	return 0;
}

static void mtk_dp_mst_connector_early_unregister(struct drm_connector *connector)
{
	struct mtk_dp_con *mtk_con = container_of(connector, struct mtk_dp_con, connector);

	mtk_dp_con_cancel_link_bad_work(mtk_con);
	if (!mtk_con->port)
		return;

	drm_dbg_kms(mtk_con->mtk_dp->drm_dev,
		    "[DPTX] connector[%s] MST early unregister\n", mtk_con->connector.name);

	drm_dp_mst_connector_early_unregister(connector, mtk_con->port);
}

static void mtk_dp_mst_connector_destroy(struct drm_connector *connector)
{
	struct mtk_dp_con *mtk_con = container_of(connector, struct mtk_dp_con, connector);

	/* Connector-list iterators hold references for users of this connector. */
	drm_dbg_kms(mtk_con->mtk_dp->drm_dev,
		    "[DPTX] connector[%s] MST destroy\n", connector->name);

	drm_connector_cleanup(connector);

	if (mtk_con->port) {
		drm_dp_mst_put_port_malloc(mtk_con->port);
		mtk_con->port = NULL;
	}

	drm_edid_free(mtk_con->drm_edid);
	mutex_destroy(&mtk_con->edid_lock);

	kfree(mtk_con);
}

static const struct drm_connector_funcs mtk_dp_mst_connector_funcs = {
	.fill_modes = drm_helper_probe_single_connector_modes,
	.late_register = mtk_dp_mst_connector_late_register,
	.early_unregister = mtk_dp_mst_connector_early_unregister,
	.reset = drm_atomic_helper_connector_reset,
	.destroy = mtk_dp_mst_connector_destroy,
	.atomic_duplicate_state = drm_atomic_helper_connector_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_connector_destroy_state,
};

/* Is @connector one of the MST connectors owned by @mtk_dp? */
bool mtk_dp_mst_is_mst_con(struct mtk_dp *mtk_dp, struct drm_connector *connector)
{
	return connector->funcs == &mtk_dp_mst_connector_funcs &&
	       container_of(connector, struct mtk_dp_con, connector)->mtk_dp == mtk_dp;
}

/* Keep @iter open while using the connector so its reference remains held. */
struct mtk_dp_con *mtk_dp_mst_con_find(struct mtk_dp *mtk_dp,
				       struct drm_connector_list_iter *iter,
				       enum dp_encoder_id encoder_id)
{
	struct drm_connector *connector;

	drm_for_each_connector_iter(connector, iter) {
		struct mtk_dp_con *mtk_con;

		if (!mtk_dp_mst_is_mst_con(mtk_dp, connector))
			continue;

		mtk_con = container_of(connector, struct mtk_dp_con, connector);
		if (mtk_dp_con_encoder(mtk_con) && mtk_con->encoder_id == encoder_id)
			return mtk_con;
	}

	return NULL;
}

static int mtk_dp_mst_connector_get_modes(struct drm_connector *connector)
{
	struct mtk_dp_con *mtk_con = container_of(connector, struct mtk_dp_con, connector);
	struct mtk_dp *mtk_dp = mtk_con->mtk_dp;
	const struct drm_edid *drm_edid;
	struct mtk_dp_audio_cfg *audio_caps;
	struct cea_sad *sads;
	int encoder_id;
	int ret;

	if (drm_connector_is_unregistered(connector) || !mtk_con->port) {
		drm_edid_connector_update(connector, NULL);
		return drm_edid_connector_add_modes(connector);
	}

	mutex_lock(&mtk_con->edid_lock);
	if (mtk_con->drm_edid) {
		drm_edid = mtk_con->drm_edid;
	} else {
		drm_edid = drm_dp_mst_edid_read(connector, &mtk_dp->mgr, mtk_con->port);
		mtk_con->drm_edid = drm_edid;
	}
	if (!drm_edid) {
		drm_edid_connector_update(connector, NULL);
		ret = drm_edid_connector_add_modes(connector);
		goto out_unlock;
	}

	drm_edid_connector_update(connector, drm_edid);
	ret = drm_edid_connector_add_modes(connector);

	/* audio caps */
	encoder_id = mtk_con->encoder_id;
	audio_caps = &mtk_dp->info[encoder_id].audio_cur_cfg;
	audio_caps->sad_count = drm_edid_to_sad(drm_edid_raw(drm_edid), &sads);
	kfree(sads);
	audio_caps->detect_monitor = drm_detect_monitor_audio(drm_edid_raw(drm_edid));

	out_unlock:
	mutex_unlock(&mtk_con->edid_lock);
	drm_dbg_kms(mtk_dp->drm_dev, "[DPTX] connector[%s] MST modes:%d\n",
		    mtk_con->connector.name, ret);

	return ret;
}

static enum drm_mode_status mtk_dp_mst_connector_mode_valid(struct drm_connector *connector,
							    struct drm_display_mode *mode)
{
	struct mtk_dp_con *mtk_con;
	struct mtk_dp *mtk_dp;
	enum drm_mode_status mode_status;
	bool dsc = false;
	u8 bpp;

	mtk_con = container_of(connector, struct mtk_dp_con, connector);
	mtk_dp = mtk_con->mtk_dp;

	if (mtk_dp->data->mst_encoder_mode_valid && mtk_dp_con_encoder(mtk_con)) {
		mode_status = mtk_dp->data->mst_encoder_mode_valid(mtk_con->encoder_id, mode);
		if (mode_status != MODE_OK)
			return mode_status;
	}

	/* MST only support RGB 8bit now */
	bpp = mtk_dp_color_get_bpp_v2(DP_PIXELFORMAT_RGB, DP_COLOR_DEPTH_8BIT);
	if (!mtk_con->port)
		return MODE_BAD;

	guard(mutex)(&mtk_dp->mst_mutex);
	mode_status = mtk_dp_mst_drv_check_mode(mtk_dp, mtk_con, mode, bpp, &dsc, NULL);

	drm_dbg_kms(mtk_dp->drm_dev,
		    "[DPTX] connector[%s] MST mode valid, status:%d, dsc:%d, Htt:%d, Vtt:%d, Hact:%d, Vact:%d, fps:%d, clk:%d\n",
		    mtk_con->connector.name, mode_status, dsc,
		    mode->htotal, mode->vtotal,
		    mode->hdisplay, mode->vdisplay,
		    drm_mode_vrefresh(mode), mode->clock);

	return mode_status;
}

static bool mtk_dp_mst_claim_encoder(struct mtk_dp *mtk_dp, struct mtk_dp_con *mtk_con,
				     struct drm_encoder *encoder, u8 encoder_id)
{
	struct drm_connector_list_iter conn_iter;
	struct drm_connector *connector;
	bool in_use = false;

	guard(mutex)(&mtk_dp->mst_encoder_lock);

	drm_connector_list_iter_begin(mtk_dp->drm_dev, &conn_iter);
	drm_for_each_connector_iter(connector, &conn_iter) {
		struct mtk_dp_con *other;

		if (!mtk_dp_mst_is_mst_con(mtk_dp, connector))
			continue;

		other = container_of(connector, struct mtk_dp_con, connector);
		if (mtk_dp_con_encoder(other) == encoder) {
			in_use = true;
			break;
		}
	}
	drm_connector_list_iter_end(&conn_iter);

	if (in_use)
		return false;

	mtk_con->encoder_id = encoder_id;
	smp_store_release(&mtk_con->encoder, encoder);
	return true;
}

static struct drm_encoder *mtk_dp_mst_get_bridge_encoder(struct mtk_dp *mtk_dp, u8 idx)
{
	struct drm_bridge *bridge;

	bridge = devm_drm_of_get_bridge(mtk_dp->dev, mtk_dp->dev->of_node,
					idx, DP_ENCODER_ENDPOINT);
	if (IS_ERR(bridge) || !bridge->encoder)
		return NULL;

	return bridge->encoder;
}

enum drm_mode_status mtk_dp_mst_encoder_mode_valid_mt8196(u8 encoder_id,
							  const struct drm_display_mode *mode)
{
	/* Only encoder 0 has dual-DSC and can drive resolutions above 4K */
	if (encoder_id != DP_ENCODER_ID_0 && mode->hdisplay > 3840)
		return MODE_BAD_HVALUE;

	return MODE_OK;
}

static struct drm_encoder *mtk_dp_mst_connector_atomic_best_encoder(struct drm_connector *connector,
								    struct drm_atomic_state *state)
{
	struct mtk_dp_con *mtk_con;
	struct mtk_dp *mtk_dp;
	struct drm_encoder *enc;
	u8 i;

	mtk_con = container_of(connector, struct mtk_dp_con, connector);
	mtk_dp = mtk_con->mtk_dp;

	if (mtk_dp_con_encoder(mtk_con))
		return mtk_dp_con_encoder(mtk_con);

	/* Fallback: use any available encoder */
	for (i = 0; i < DP_ENCODER_NUM; i++) {
		enc = mtk_dp_mst_get_bridge_encoder(mtk_dp, i);
		if (!enc)
			continue;

		if (mtk_dp_mst_claim_encoder(mtk_dp, mtk_con, enc, i)) {
			drm_dbg_kms(mtk_dp->drm_dev,
				    "[DPTX] connector[%s] MST best encoder, assigned dp_intf[%d]\n",
				    mtk_con->connector.name, i);
			return enc;
		}
	}

	drm_dbg_kms(mtk_dp->drm_dev, "[DPTX] best encoder, fail to find encoder!");

	return NULL;
}

static int mtk_dp_mst_connector_atomic_check(struct drm_connector *connector,
			struct drm_atomic_state *state)
{
	struct mtk_dp_con *mtk_con = container_of(connector, struct mtk_dp_con, connector);
	struct mtk_dp *mtk_dp = mtk_con->mtk_dp;
	struct drm_dp_mst_topology_state *mst_state;

	drm_dbg_kms(mtk_dp->drm_dev,
		    "[DPTX] connector[%s] MST atomic check\n", mtk_con->connector.name);

	if (!mtk_con->port)
		return 0;

	/* drv_stop() needs the in-flight topology state when it removes payloads. */
	mst_state = drm_atomic_get_mst_topology_state(state, &mtk_dp->mgr);
	if (IS_ERR(mst_state)) {
		dev_err(mtk_dp->dev, "[DPTX] fail to get MST state for connector atomic check: %ld\n",
			PTR_ERR(mst_state));
		return PTR_ERR(mst_state);
	}

	/* The port may already be detached during hot-unplug. */
	if (!mtk_con->port->connector)
		return 0;

	return drm_dp_atomic_release_time_slots(state, &mtk_dp->mgr, mtk_con->port);
}

static int mtk_dp_mst_connector_detect(struct drm_connector *connector,
			struct drm_modeset_acquire_ctx *ctx, bool force)
{
	struct mtk_dp_con *mtk_con = container_of(connector, struct mtk_dp_con, connector);
	struct mtk_dp *mtk_dp = mtk_con->mtk_dp;
	int ret;

	if (drm_connector_is_unregistered(connector) || !mtk_con->port)
		return connector_status_disconnected;

	ret = drm_dp_mst_detect_port(connector, ctx, &mtk_dp->mgr, mtk_con->port);
	mutex_lock(&mtk_con->edid_lock);
	if (ret != connector_status_connected && mtk_con->drm_edid) {
		drm_dbg_kms(mtk_dp->drm_dev,
			    "[DPTX] connector[%s] invalidating cached EDID\n",
			    mtk_con->connector.name);
		drm_edid_free(mtk_con->drm_edid);
		mtk_con->drm_edid = NULL;
	}
	mutex_unlock(&mtk_con->edid_lock);

	drm_dbg_kms(mtk_dp->drm_dev,
		    "[DPTX] connector[%s] MST detect:%d\n", mtk_con->connector.name, ret);

	return ret;
}

static const struct drm_connector_helper_funcs mtk_dp_mst_connector_helper_funcs = {
	.get_modes = mtk_dp_mst_connector_get_modes,
	.mode_valid = mtk_dp_mst_connector_mode_valid,
	.atomic_best_encoder = mtk_dp_mst_connector_atomic_best_encoder,
	.atomic_check = mtk_dp_mst_connector_atomic_check,
	.detect_ctx = mtk_dp_mst_connector_detect,
};

/*
 * Detect DSC passthrough capability and fix up passthrough_aux when the
 * framework's drm_dp_mst_dsc_aux_for_port() missed it (endpoint DPCD
 * not ready at the time of the call).
 */
static void mtk_dp_mst_detect_dsc_passthrough(struct mtk_dp *mtk_dp,
					       struct mtk_dp_con *mtk_con)
{
	struct drm_dp_mst_port *port = mtk_con->port;
	struct drm_dp_mst_port *upstream_port;
	u8 upstream_dsc = 0, endpoint_dsc = 0, endpoint_fec = 0;

	drm_dp_dpcd_read(&port->aux, DP_DSC_SUPPORT, &endpoint_dsc, 1);
	drm_dp_dpcd_read(&port->aux, DP_FEC_CAPABILITY, &endpoint_fec, 1);

	upstream_port = port->parent ? port->parent->port_parent : NULL;
	if (upstream_port)
		drm_dp_dpcd_read(&upstream_port->aux,
				 DP_DSC_SUPPORT, &upstream_dsc, 1);
	else
		drm_dp_dpcd_read(&mtk_dp->aux, DP_DSC_SUPPORT, &upstream_dsc, 1);

	drm_dbg_kms(mtk_dp->drm_dev,
		    "[DPTX] caps: ep=0x%02x, fec=0x%02x, up=0x%02x, dsc_aux=%s, passthrough=%s\n",
		    endpoint_dsc, endpoint_fec, upstream_dsc,
		    mtk_con->dsc_aux ? (mtk_con->dsc_aux == &port->aux ? "ep" : "up") : "NULL",
		    port->passthrough_aux ? "yes" : "no");

	/*
	 * If hub supports passthrough but drm_dp_mst_dsc_aux_for_port()
	 * didn't set passthrough_aux (endpoint DPCD not ready yet),
	 * manually set it so DSC pass-through can work.
	 */
	if ((upstream_dsc & DP_DSC_PASSTHROUGH_IS_SUPPORTED) &&
	    (endpoint_dsc & DP_DSC_DECOMPRESSION_IS_SUPPORTED) &&
	    (endpoint_fec & DP_FEC_CAPABLE) &&
	    !port->passthrough_aux) {
		upstream_port = port->parent ? port->parent->port_parent : NULL;
		if (upstream_port) {
			port->passthrough_aux = &upstream_port->aux;
			mtk_con->dsc_aux = &port->aux;
		} else {
			port->passthrough_aux = &mtk_dp->aux;
			mtk_con->dsc_aux = &port->aux;
		}
		drm_dbg_kms(mtk_dp->drm_dev,
			    "[DPTX] Manually set passthrough_aux for port\n");
	}
}

static struct drm_connector *mtk_dp_add_connector(struct drm_dp_mst_topology_mgr *mgr,
								struct drm_dp_mst_port *port,
								const char *pathprop)
{
	struct mtk_dp_con *mtk_con;
	struct drm_connector *connector;
	struct drm_encoder *encoder;
	struct mtk_dp *mtk_dp;
	int ret;
	u8 i;

	mtk_dp = container_of(mgr, struct mtk_dp, mgr);

	mtk_con = kzalloc(sizeof(*mtk_con), GFP_KERNEL);
	if (!mtk_con)
		return NULL;

	mtk_con->dp_mode = DRM_DP_MST;
	mtk_con->mtk_dp = mtk_dp;
	mtk_con->port = port;
	mutex_init(&mtk_con->edid_lock);
	mtk_dp_con_init_link_bad_work(mtk_con);
	drm_dp_mst_get_port_malloc(port);

	mtk_con->dsc_aux = drm_dp_mst_dsc_aux_for_port(port);
	mtk_dp_mst_detect_dsc_passthrough(mtk_dp, mtk_con);
	mtk_dp_mst_drv_read_port_dsc_caps(mtk_dp, mtk_con);
	mtk_con->dsc_hblank_expansion_quirk =
		mtk_dp_mst_drv_detect_dsc_hblank_expansion_quirk(mtk_con);

	connector = &mtk_con->connector;
	ret = drm_connector_init(mtk_dp->drm_dev, connector, &mtk_dp_mst_connector_funcs,
			DRM_MODE_CONNECTOR_DisplayPort);
	if (ret) {
		dev_err(mtk_dp->dev, "[DPTX] create con, fail to init connector!\n");
		drm_dp_mst_put_port_malloc(port);
		mutex_destroy(&mtk_con->edid_lock);
		kfree(mtk_con);
		return NULL;
	}
	drm_connector_helper_add(connector, &mtk_dp_mst_connector_helper_funcs);

	/* Encoder resources are limited; only end-device ports reserve one. */
	if (port->pdt == DP_PEER_DEVICE_SST_SINK ||
	    port->pdt == DP_PEER_DEVICE_DP_LEGACY_CONV ||
	    (port->pdt == DP_PEER_DEVICE_MST_BRANCHING && !port->mcs)) {
		encoder = mtk_dp_mst_connector_atomic_best_encoder(connector, NULL);
		if (encoder) {
			drm_connector_attach_encoder(connector, encoder);
			drm_dbg_kms(mtk_dp->drm_dev,
				    "[DPTX] connector[%s] attached encoder[%d] pdt=%u mcs=%s\n",
				    connector->name, mtk_con->encoder_id, port->pdt,
				    port->mcs ? "true" : "false");
		}
	} else {
		/* Empty ports can become sinks without recreating their connectors. */
		for (i = 0; i < DP_ENCODER_NUM; i++) {
			encoder = mtk_dp_mst_get_bridge_encoder(mtk_dp, i);
			if (encoder)
				drm_connector_attach_encoder(connector, encoder);
		}
		drm_dbg_kms(mtk_dp->drm_dev,
			    "[DPTX] connector[%s] deferred encoder selection pdt=%u mcs=%s\n",
			    connector->name, port->pdt, port->mcs ? "true" : "false");
	}

	if (mtk_con->connector.funcs->reset)
		mtk_con->connector.funcs->reset(&mtk_con->connector);

	drm_connector_attach_content_protection_property(&mtk_con->connector, true);
	connector->max_bpc_property = mtk_dp->max_bpc_property;
	if (connector->max_bpc_property)
		drm_connector_attach_max_bpc_property(connector, 8, 10);

	/* Userspace identifies MST ports by PATH; attach before setting the value. */
	drm_object_attach_property(&connector->base,
				   mtk_dp->drm_dev->mode_config.path_property, 0);
	ret = drm_connector_set_path_property(connector, pathprop);
	if (ret) {
		dev_err(mtk_dp->dev,
			"[DPTX] create con, fail to set path property:%d\n", ret);
		drm_connector_put(connector);
		return NULL;
	}

	ret = drm_connector_register(&mtk_con->connector);
	if (ret) {
		drm_dbg_kms(mtk_dp->drm_dev,
			    "[DPTX] create con, fail to register connector:%d\n", ret);
		/* The destroy hook owns the initialized connector and port reference. */
		drm_connector_put(connector);
		return NULL;
	}

	drm_dbg_kms(mtk_dp->drm_dev, "[DPTX] create con, create MST connector[%s]\n",
		    connector->name);

	return connector;
}

/*
 * Wake the HPD event thread to poll ESI while the MST core waits for a
 * sideband reply. Handling ESI here could retrain the link on an atomic
 * commit path.
 */
static void mtk_dp_mst_poll_hpd_irq(struct drm_dp_mst_topology_mgr *mgr)
{
	struct mtk_dp *mtk_dp = container_of(mgr, struct mtk_dp, mgr);
	unsigned long flags;

	spin_lock_irqsave(&mtk_dp->irq_thread_lock, flags);
	mtk_dp->training_info.phy_status |= HPD_INT_EVENT;
	spin_unlock_irqrestore(&mtk_dp->irq_thread_lock, flags);

	irq_wake_thread(mtk_dp->irq, mtk_dp);
}

static const struct drm_dp_mst_topology_cbs mtk_mst_topology_cbs = {
	.add_connector = mtk_dp_add_connector,
	.poll_hpd_irq = mtk_dp_mst_poll_hpd_irq,
};

void mtk_dp_mst_drv_init(struct mtk_dp *mtk_dp)
{
	int ret = 0;
	int conn_base_id = 0;

	drm_dbg_kms(mtk_dp->drm_dev, "[DPTX] MST init\n");

	mtk_dp->mgr.cbs = &mtk_mst_topology_cbs;
	ret = drm_dp_mst_topology_mgr_init(&mtk_dp->mgr, mtk_dp->drm_dev, &mtk_dp->aux,
			DPTX_DPCD_TRANS_BYTES_MAX, DP_ENCODER_NUM, conn_base_id);
	if (ret < 0)
		dev_err(mtk_dp->dev, "[DPTX] fail to init mst topology mgr!\n");
}

void mtk_dp_mst_drv_deinit(struct mtk_dp *mtk_dp)
{
	drm_dbg_kms(mtk_dp->drm_dev, "[DPTX] MST deinit\n");

	drm_dp_mst_topology_mgr_destroy(&mtk_dp->mgr);
	mtk_dp->mgr.cbs = NULL;
}
