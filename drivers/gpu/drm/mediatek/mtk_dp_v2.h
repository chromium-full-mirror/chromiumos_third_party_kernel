/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (c) 2024 MediaTek Inc.
 */

#ifndef __MTK_DP_V2_H__
#define __MTK_DP_V2_H__

#include <drm/drm_atomic_helper.h>
#include "mtk_dp_common.h"

#define IS_EVEN(x) (((x) & 1) == 0)
#define IS_MULTIPLE_OF_4(x) (((x) & 3) == 0)

extern const struct drm_encoder_helper_funcs mtk_dp_encoder_helper_funcs;

u32 mtk_dp_read_v2(struct mtk_dp *mtk_dp, u32 offset);
void mtk_dp_mask_v2(struct mtk_dp *mtk_dp, u32 offset, u32 val, u32 mask);
void mtk_dp_write_byte_v2(struct mtk_dp *mtk_dp, u32 addr, u8 val, u32 mask);
void mtk_dp_video_enable_v2(struct mtk_dp *mtk_dp, const enum dp_encoder_id encoder_id);
void mtk_dp_video_disable_v2(struct mtk_dp *mtk_dp, const enum dp_encoder_id encoder_id,
			     struct mtk_dp_con *mtk_con);
void mtk_dp_audio_pg_enable_v2(struct mtk_dp *mtk_dp, const enum dp_encoder_id encoder_id,
			       int channel, int fs, u8 enable);
void mtk_dp_audio_config_v2(struct mtk_dp *mtk_dp, const enum dp_encoder_id encoder_id);
void mtk_dp_audio_mute_v2(struct mtk_dp *mtk_dp, const enum dp_encoder_id encoder_id, bool enable);
void mtk_dp_video_mute_v2(struct mtk_dp *mtk_dp, const enum dp_encoder_id encoder_id, bool enable);
u8 mtk_dp_color_get_bpp_v2(u8 color_format, u8 color_depth);
bool mtk_dp_parse_audio_cap_v2(struct mtk_dp *mtk_dp, struct mtk_dp_audio_cfg *cfg);
int mtk_dp_update_bits_v2(struct mtk_dp *mtk_dp, u32 offset, u32 val, u32 mask);
void mtk_dp_audio_update_plugged_status_v2(struct mtk_dp *mtk_dp);
void mtk_dp_hdcp_update_value(struct mtk_dp *mtk_dp);
void mtk_dp_hdcp_enable(struct mtk_dp *mtk_dp);
void mtk_dp_hdcp_disable(struct mtk_dp *mtk_dp);
bool mtk_dp_hdcp_need_hdcp(struct mtk_dp *mtk_dp);
u32 mtk_dp_dsc_cal_clock_v2(struct drm_display_mode *mode);
void mtk_dp_dsc_check_prepare_v2(struct mtk_dp *mtk_dp, const enum dp_encoder_id encoder_id);
int mtk_dp_set_dsc_decompression_flag_v2(struct drm_dp_aux *aux, u8 flag, bool set);
void mtk_dp_fec_enable_v2(struct mtk_dp *mtk_dp);
void mtk_dp_con_init_link_bad_work(struct mtk_dp_con *mtk_con);
void mtk_dp_con_cancel_link_bad_work(struct mtk_dp_con *mtk_con);

static inline bool mtk_dp_timing_alignment_valid(struct mtk_dp *mtk_dp, struct drm_display_mode *mode)
{
	u16 hfront_porch, hsync_len, hback_porch;

	hfront_porch = mode->hsync_start - mode->hdisplay;
	hsync_len = mode->hsync_end - mode->hsync_start;
	hback_porch = mode->htotal - mode->hsync_end;

	if (!IS_EVEN(mode->hdisplay) || !IS_MULTIPLE_OF_4(hfront_porch) ||
	    !IS_MULTIPLE_OF_4(hsync_len) || !IS_MULTIPLE_OF_4(hback_porch) ||
	    !IS_MULTIPLE_OF_4(mode->htotal)) {
		dev_err(mtk_dp->dev, "[DPTX] dp timing not meet alignment\n");
		return false;
	}

	return true;
}

/* Pairs with the release store when the MST connector claims its encoder. */
static inline struct drm_encoder *mtk_dp_con_encoder(struct mtk_dp_con *mtk_con)
{
	return smp_load_acquire(&mtk_con->encoder);
}

static inline bool mst_con_with_encoder(struct mtk_dp_con *mtk_con)
{
	return mtk_con && mtk_dp_con_encoder(mtk_con) && mtk_con->dp_mode == DRM_DP_MST;
}

/* Return the SST connector when it is attached to @encoder_id. */
static inline struct mtk_dp_con *mtk_dp_sst_con_by_encoder(struct mtk_dp *mtk_dp,
							   int encoder_id)
{
	struct mtk_dp_con *mtk_con = mtk_dp->sst_con;

	if (!mtk_con || !mtk_con->encoder || mtk_con->encoder_id != encoder_id)
		return NULL;

	return mtk_con;
}
#endif
