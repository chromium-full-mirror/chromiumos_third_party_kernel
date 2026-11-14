/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 *
 * (C) COPYRIGHT 2026 ARM Limited. All rights reserved.
 *
 * This program is free software and is provided to you under the terms of the
 * GNU General Public License version 2 as published by the Free Software
 * Foundation, and any use by you of this program is subject to the terms
 * of such GNU license.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, you can access it online at
 * http://www.gnu.org/licenses/gpl-2.0.html.
 *
 */

#ifndef _KBASE_CSF_TEST_H_
#define _KBASE_CSF_TEST_H_

#include <linux/types.h>

struct kbase_context;
struct kbase_device;
struct kbase_queue;
struct kbase_queue_group;

#if MALI_UNIT_TEST
int get_user_pages_mmap_handle(struct kbase_context *kctx, struct kbase_queue *queue);
void unbind_stopped_queue(struct kbase_context *kctx, struct kbase_queue *queue);
int csg_reg_update_on_csis(struct kbase_device *kbdev, struct kbase_queue_group *group,
			   struct kbase_queue_group *prev_grp);
void sched_evict_group(struct kbase_queue_group *group, bool fault,
		       bool update_non_idle_offslot_grps_cnt_from_run_state);
#endif

#endif /* _KBASE_CSF_TEST_H_ */
