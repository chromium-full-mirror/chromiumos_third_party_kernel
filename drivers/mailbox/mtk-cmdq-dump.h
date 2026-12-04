/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (c) 2026 MediaTek Inc.
 */

#ifndef __MTK_CMDQ_DUMP_H__
#define __MTK_CMDQ_DUMP_H__

#include <linux/types.h>

struct cmdq;
struct cmdq_thread;

/* The part of struct gce_plat that the dump needs */
struct cmdq_dump_plat {
	u32		thread_nr;
	u8		shift;
	dma_addr_t	mminfra_offset;
	u32		secure_thread_min;
	u32		secure_thread_nr;
};

enum cmdq_dump_reason {
	CMDQ_DUMP_ERROR,
	CMDQ_DUMP_FLUSH_TIMEOUT,
	CMDQ_DUMP_DEBUGFS,	/* internal, read from debugfs */
};

void cmdq_dump_init(struct cmdq *cmdq, const struct cmdq_dump_plat *plat);
void cmdq_dump_auto(struct cmdq *cmdq, struct cmdq_thread *thread,
		    enum cmdq_dump_reason reason, u32 arg);

#ifdef CONFIG_DEBUG_FS
void cmdq_dump_debugfs_init(struct cmdq *cmdq);
void cmdq_dump_debugfs_exit(struct cmdq *cmdq);
#else
static inline void cmdq_dump_debugfs_init(struct cmdq *cmdq) {}
static inline void cmdq_dump_debugfs_exit(struct cmdq *cmdq) {}
#endif

#endif /* __MTK_CMDQ_DUMP_H__ */
